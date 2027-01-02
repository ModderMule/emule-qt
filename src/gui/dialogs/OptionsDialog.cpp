#include "pch.h"
#include "dialogs/VpnPromo.h"
#include "utils/FileAssociation.h"
#include "dialogs/FolderPickerDialog.h"
#include "controls/FolderTreeModel.h"
#include "controls/TreeLoadSpinner.h"
#include "utils/DiskWaitWatch.h"
#include "utils/FileDialogs.h"
#include "utils/FileMissingNotice.h"
#include "utils/FolderLister.h"
#include "utils/PathUtils.h"
#include "dialogs/OptionsDialog.h"
#include "dialogs/BtI2pPage.h"
#include "dialogs/BtSecurityPage.h"
#include "dialogs/TrackerListDialog.h"
#include "utils/Log.h"
#include "utils/MenuUtils.h"
#include "dialogs/IntegrationsPage.h"
#include "dialogs/AutomationPage.h"
#include "dialogs/UploadsPage.h"
#include "dialogs/Ed3kHosterUploadPage.h"
#include "utils/ClientIcons.h"
#include "dialogs/Ed3kOptionsPages.h"
#include "dialogs/FirstStartWizard.h"
#include "dialogs/PortChangeNotice.h"
#include "dialogs/PortMapStatusText.h"
#include "dialogs/PrefSaveNotice.h"
#include "utils/AsyncMessageBox.h"
#include "utils/IpcFeedback.h"

#include "app/AppConfig.h"
#include "app/AutoStart.h"
#include "app/CoreAttachment.h"
#include "dialogs/CoreScriptDialog.h"
#include "dialogs/PhonePairDialog.h"
#include "app/UiState.h"
#include "app/Ed2kSchemeHandler.h"
#include "app/IpcClient.h"
#include "app/KnownCores.h"
#include "controls/AbstractListView.h"
#include "controls/AccordionSidebar.h"
#include "dialogs/OptionsSearch.h"
#include "controls/BarShader.h"
#include "controls/ContentScrollArea.h"
#include "panels/StatisticsPanel.h"
#include "net/DohResolver.h"
#include "ipfilter/IpFilterUpdater.h"
#include "net/HttpFileDownload.h"
#include "prefs/Preferences.h"
#include "prefs/SpeedRules.h"
#include "net/SmtpClient.h"
#include "dialogs/PortTest.h"
#include "dialogs/RouterPage.h"
#include "dialogs/TextFileEditDialog.h"
#include "utils/Appearance.h"
#include "utils/CountryFlags.h"
#include "utils/FileTypeIcons.h"
#include "utils/DialogSizing.h"
#include "utils/SpinBoxWidth.h"
#include "utils/SearchMethods.h"
#include "utils/SharedDirState.h"
#include "utils/StatusBarNotifier.h"
#include "utils/WebServices.h"
#include "utils/StringUtils.h"
#include "utils/UrlPrefField.h"

#include "IpcMessage.h"
#include "app/SkinIcons.h"

#include <cstdint>
#include <iterator>   // std::size, for the sidebar table asserts

#include <QCborArray>
#include <QCollator>
#include <QApplication>
#include <QCoreApplication>

#include <QButtonGroup>
#include <QCheckBox>
#include <QSystemTrayIcon>
#include <QColorDialog>
#include <QComboBox>
#include <QGridLayout>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QFile>

#include <algorithm>
#include <utility>
#include <array>
#include <tuple>
#include <QFontDialog>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include "utils/OtherFunctions.h"
#include "utils/ScrollMessageBox.h"
#include "utils/ShareCheck.h"

#include <QInputDialog>
#include <QListWidget>
#include <QLabel>
#include <QLineEdit>
#include <QFormLayout>
#include <QMenu>
#include <QTimeEdit>
#include <QRadioButton>
#include <QScrollArea>
#include <QSoundEffect>
#include <QHostAddress>
#include <QMessageBox>
#include <QDate>
#include <QLocale>
#include <QPainter>
#include <QPointer>
#include <QProcess>
#include <QPainter>
#include <QScopedValueRollback>
#include <QPushButton>
#include <QScreen>
#include <QSlider>
#include <QDoubleSpinBox>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QShortcut>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QStyle>
#include <QTabWidget>
#include <QTimer>
#include <QTreeView>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrlQuery>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QVBoxLayout>
#include "utils/DateTimeFormat.h"
#include "utils/SliderSpeedTip.h"

namespace eMule {

// Bind combo: the OS interface id beside the stored adapter name
constexpr int kRawNameRole = Qt::UserRole + 1;
constexpr int kNoRouteRole = Qt::UserRole + 2;   ///< bind entry: interface has no default route

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

OptionsDialog::OptionsDialog(IpcClient* ipc, StatisticsPanel* statsPanel,
                             QWidget* parent)
    : RememberedSizeDialog(parent)
    , m_ipc(ipc)
    , m_statsPanel(statsPanel)
{
    setWindowTitle(tr("Options"));
    // before the pages: their folder reads find it
    m_diskWait = new DiskWaitWatch(this);
    connect(m_diskWait, &DiskWaitWatch::waitingChanged, this, &OptionsDialog::updateWindowTitle);

    // A feed can finish a poll while this dialog is open — from its own
    // schedule, not only from Check now — so the table updates in place rather
    // than going stale until the next time the page is opened.
    if (m_ipc) {
        connect(m_ipc, &IpcClient::indexerFeedStatus, this,
                [this](const Ipc::IpcMessage& msg) {
            applyFeedStatus(msg.fieldMap(0));
        });
    }

    auto* mainLayout = new QHBoxLayout;

    // Left sidebar. No setFixedWidth: 200 px was already tight for "Messages and
    // Comments" with a 16 px icon, and the accordion adds bold group captions on top --
    // AccordionSidebar::sizeHint() measures them instead.
    m_sidebar = new AccordionSidebar(this);
    setupSidebar();
    // Search box over the sidebar (issue #193); not in MFC
    auto* sideColumn = new QWidget(this);
    sideColumn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    auto* sideLayout = new QVBoxLayout(sideColumn);
    sideLayout->setContentsMargins(0, 0, 0, 0);
    m_searchEdit = new QLineEdit(sideColumn);
    m_searchEdit->setObjectName(QStringLiteral("optionsSearch"));
    m_searchEdit->setPlaceholderText(tr("Search options"));
    m_searchEdit->setToolTip(tr("Find a setting by name: pages without a match are hidden,"
                                " matches are highlighted.\nEnter: next page, Esc: clear"));
    sideLayout->addWidget(m_searchEdit);
    sideLayout->addWidget(m_sidebar, 1);
    mainLayout->addWidget(sideColumn);
    connect(new QShortcut(QKeySequence::Find, this), &QShortcut::activated, this, [this] {
        m_searchEdit->setFocus(Qt::ShortcutFocusReason);
        m_searchEdit->selectAll();
    });

    // TreePropSheet::PreTranslateMessage (TreePropSheet.cpp:842): Ctrl+Tab / Ctrl+PgDn
    // next page, Ctrl+Shift+Tab / Ctrl+PgUp previous.
    for (const auto& [keys, step] : {std::pair{QKeySequence::NextChild, 1},
                                     std::pair{QKeySequence::PreviousChild, -1}}) {
        connect(new QShortcut(keys, this), &QShortcut::activated,
                this, [this, step] { m_sidebar->stepCurrentItem(step); });
    }
    connect(new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_PageDown), this),
            &QShortcut::activated, this, [this] { m_sidebar->stepCurrentItem(1); });
    connect(new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_PageUp), this),
            &QShortcut::activated, this, [this] { m_sidebar->stepCurrentItem(-1); });

    // Right side: header + pages + buttons
    auto* rightLayout = new QVBoxLayout;

    // Page header (icon + title on blue background)
    m_pageHeader = new QLabel(this);
    m_pageHeader->setAutoFillBackground(true);
    auto pal = m_pageHeader->palette();
    pal.setColor(QPalette::Window, QColor(0x33, 0x66, 0xCC));
    pal.setColor(QPalette::WindowText, Qt::white);
    m_pageHeader->setPalette(pal);
    m_pageHeader->setFont([this] {
        auto f = font();
        f.setBold(true);
        f.setPointSize(f.pointSize() + 2);
        return f;
    }());
    m_pageHeader->setContentsMargins(8, 4, 8, 4);
    rightLayout->addWidget(m_pageHeader);

    // Stacked pages
    m_pages = new QStackedWidget(this);
    setupPages();
    m_search = new OptionsSearch(m_searchEdit, m_pages, m_sidebar, this);
    rightLayout->addWidget(m_pages, 1);

    // Buttons (matching MFC: OK, Cancel, Apply, Help)
    setupButtons();
    auto* btnLayout = new QHBoxLayout;
    btnLayout->addStretch();
    auto* okBtn = m_okBtn = new QPushButton(tr("OK"), this);
    auto* cancelBtn = new QPushButton(tr("Cancel"), this);
    m_applyBtn = new QPushButton(tr("Apply"), this);
    auto* helpBtn = new QPushButton(tr("Help"), this);
    connect(helpBtn, &QPushButton::clicked, this, [] {
        QDesktopServices::openUrl(QUrl(QStringLiteral("https://emule-qt.org")));
    });
    okBtn->setDefault(true);
    // Platform order: Windows keeps MFC's OK, Cancel, Apply, Help
    auto* buttonBox = new QDialogButtonBox(this);
    buttonBox->addButton(okBtn, QDialogButtonBox::AcceptRole);
    buttonBox->addButton(cancelBtn, QDialogButtonBox::RejectRole);
    buttonBox->addButton(m_applyBtn, QDialogButtonBox::ApplyRole);
    buttonBox->addButton(helpBtn, QDialogButtonBox::HelpRole);
    btnLayout->addWidget(buttonBox);
    rightLayout->addLayout(btnLayout);

    mainLayout->addLayout(rightLayout, 1);
    setLayout(mainLayout);

    // Connections
    connect(m_sidebar, &AccordionSidebar::currentItemChanged,
            this, &OptionsDialog::onPageChanged);
    connect(okBtn, &QPushButton::clicked, this, &OptionsDialog::onOk);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_applyBtn, &QPushButton::clicked, this, &OptionsDialog::onApply);

    // Restore last selected page — General when unset or out of range (a stale
    // index from an older build must not silently land on some other page).
    // the old Feeds page lives on as a tab of Indexers/RSS
    const int storedPage = theUiState.optionsLastPage() == PageFeeds ? int{PageIndexers}
                                                                     : theUiState.optionsLastPage();
    const int lastPage =
        hasPage(storedPage) ? storedPage : int{PageGeneral};
    m_sidebar->setCurrentItemId(lastPage);
    onPageChanged(lastPage);
    if (theUiState.optionsLastPage() == PageFeeds && m_indexerTabs)
        m_indexerTabs->setCurrentIndex(1);   // as selectPage(PageFeeds)

    // Load current settings into controls (before wiring change signals
    // so that loading doesn't immediately mark the dialog dirty).
    loadSettings();

    // Apply starts disabled — enabled only when a setting changes.
    m_applyBtn->setEnabled(false);

    // Wire change signals from all editable controls to markDirty.
    connect(m_nickEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_promptOnExitCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_startMinimizedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_versionCheckBox, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_versionCheckDaysSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_bringToFrontCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_coreAddressEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_corePortSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_coreTokenEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_langCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    connect(m_enableOnlineSigCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_preventStandbyCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showSplashCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_startWithOSCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    // Display page
    connect(m_depth3DSlider, &QSlider::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_tooltipDelaySpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_showTrayIconCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_minimizeToTrayCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_closeToTrayCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_transferDoubleClickCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showDwlPercentageCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_downloadBarModeCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    connect(m_simpleUploadBarCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showNetworkNamesCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_dateFormatCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    // the language sample follows the General page's pick before it is saved
    connect(m_langCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::refreshDateFormatSamples);
    connect(m_showActiveDownloadsBoldCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showRatesInTitleCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showStatusBarFreeSpaceCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showStatusBarSessionTotalsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showCatTabInfosCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_categoryListCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_categoryTabLimitSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_categoryListGroupsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_autoRemoveFinishedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showTransToolbarCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    for (QCheckBox* c : {m_downloadStatusFilterCheck, m_torrentStatusFilterCheck, m_hosterStatusFilterCheck})
        connect(c, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_downloadSortHistoryCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showSpeedGraphCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_speedGraphTimeSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_storeSearchesCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showTaskbarProgressCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_disableKnownClientListCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_disableQueueListCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_useAutoCompletionCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_useOriginalIconsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showCountryFlagsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_systemFileIconsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_geoIpSourceCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    connect(m_geoIpAccountEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_geoIpLicenseEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_geoIpAutoUpdateCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    // Connection page
    connect(m_capacityDownloadSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_capacityUploadSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    // their value waits for the end of typing, Apply does not
    for (QSpinBox* spin : {m_capacityDownloadSpin, m_capacityUploadSpin})
        if (auto* edit = spin->findChild<QLineEdit*>())
            connect(edit, &QLineEdit::textEdited, this, &OptionsDialog::markDirty);
    connect(m_downloadLimitCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_uploadLimitCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    for (QCheckBox* box : {m_limitUsenetCheck, m_limitBtCheck, m_limitHosterCheck})
        connect(box, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_downloadLimitSlider, &QSlider::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_uploadLimitSlider, &QSlider::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_tcpPortSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_udpPortSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_bindInterfaceCombo, &QComboBox::currentTextChanged, this, &OptionsDialog::markDirty);
    connect(m_bindInterfaceCombo, &QComboBox::activated, this, [this] { showTextStart(m_bindInterfaceCombo); });
    connect(m_bindInterfaceCombo, &QComboBox::currentTextChanged, this, &OptionsDialog::updateBindHint);
    connect(m_randomPortsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_randomPortMinSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_randomPortMaxSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_upnpCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_maxSourcesSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_maxConnectionsSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_autoConnectCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_reconnectCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_connCheckerCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_connCheckerUrlEdit, &QLineEdit::textEdited, this, &OptionsDialog::markDirty);
    connect(m_overheadCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_kadEnabledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ed2kEnabledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ipv6PrivacyAddressCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    // Server page
    connect(m_addServersFromServerCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_addServersFromClientsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_safeServerConnectCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_natTraversalCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_natDialUnlistedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_natTraversalCheck, &QCheckBox::toggled, m_natDialUnlistedCheck, &QCheckBox::setEnabled);
    connect(m_autoConnectStaticOnlyCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_useServerPrioritiesCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_useUserSortedServerListCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_deadServerRetriesSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_removeDeadServersCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_globalSearchMaxFilesSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_autoUpdateServerListCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_smartLowIdCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_serverPreferIPv6Check, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_reachabilityWatchCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_manualHighPrioCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    // Proxy page
    connect(m_proxyEnableCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_proxyTypeCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    connect(m_proxyHostEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_proxyPortSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_proxyAuthCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_proxyUserEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_proxyPasswordEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_proxyUsenetCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_proxyDohCombo, &QComboBox::currentTextChanged, this, &OptionsDialog::markDirty);

    // Directories page
    connect(m_incomingDirEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    // a check, not a folder loading or losing its arrow
    connect(m_folderTreeModel, &QAbstractItemModel::dataChanged, this,
            [this](const QModelIndex&, const QModelIndex&, const QList<int>& roles) {
                if (roles.contains(Qt::CheckStateRole))
                    markDirty();
            });

    // Files page
    connect(m_addFilesPausedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_saveLoadSourcesCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_autoSharedFilesPrioCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_autoDownloadPrioCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_autoCleanupFilenamesCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_transferFullChunksCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_previewPrioCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_downloadSeekingCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_watchClipboardCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_knownLinkPopupCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_advancedCalcRemainingCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_startNextPausedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_preferSameCatCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_onlySameCatCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_rememberDownloadedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_rememberCancelledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_autoRenameMajorityCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_watchSharedDirsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_sharedDirsPollSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_seenFileIndexCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_archivePasswordsEdit, &QPlainTextEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_skippedShareExtsEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_archiveRecursiveCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_videoPlayerCmdEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_videoPlayerArgsEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_previewSkipsGapsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    // Notifications page
    connect(m_noSoundRadio, &QRadioButton::toggled, this, &OptionsDialog::markDirty);
    connect(m_playSoundRadio, &QRadioButton::toggled, this, &OptionsDialog::markDirty);
    connect(m_soundFileEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_notifyLogCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_notifyChatCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_notifyChatMsgCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_notifyDownloadAddedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_notifyDownloadFinishedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_notifyOpenFinishedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_notifyNewVersionCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_notifyUrgentCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_emailEnabledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_emailRecipientEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_emailSenderEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);

    // Messages and Comments page
    connect(m_messageFilterEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_msgFriendsOnlyCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_advancedSpamFilterCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_requireCaptchaCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showSmileysCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_commentFilterEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_indicateRatingsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_chatSoundCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_chatAlertCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    connect(m_chatUnreadBadgeCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_chatWebLinksCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_chatModStarCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_chatRoomPrivateCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_chatRoomMediaCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_chatRoomVideosCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    // Security page
    connect(m_filterServersByIPCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ipFilterEnabledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ipFilterLevelSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_viewSharedGroup, &QButtonGroup::idToggled, this, &OptionsDialog::markDirty);
    connect(m_ed3kBrowseGroup, &QButtonGroup::idToggled, this, &OptionsDialog::markDirty);
    connect(m_ed3kBrowseAnonCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_cryptLayerRequestedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_cryptLayerRequiredCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_cryptLayerDisableCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_natTraversalStrictObfuscationCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_useSecureIdentCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_enableSearchResultFilterCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ipFilterUpdateUrlEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_ipFilterAutoUpdateCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ipFilterUpdateDaysSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_antiLeecherCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_antiLeecherLevelCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    connect(m_clientAnalyzerCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    // Extended page
    connect(m_maxConPerFiveSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_maxHalfOpenSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_maxServedBuddiesSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_serverKeepAliveSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    for (const auto& [id, check] : std::as_const(m_searchMethodChecks))
        connect(check, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_useCreditSystemCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_rememberUploadQueueCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_disableEd2kCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_filterLANIPsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showExtControlsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_a4afSaveCpuCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_disableArchPreviewCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ed2kHostnameEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_ed2kLinkAdvertiseIPv6Check, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_checkDiskspaceCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_minFreeDiskSpaceSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_hashingDiskLoadSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_commitFilesGroup, &QButtonGroup::idToggled, this, &OptionsDialog::markDirty);
    connect(m_extractMetaDataGroup, &QButtonGroup::idToggled, this, &OptionsDialog::markDirty);
    connect(m_logToDiskCoreCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logToDiskGuiCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_verboseCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logSourceExchangeCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_serverVerboseCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    for (auto* c : {m_btVerboseCheck, m_btPeerConnectCheck, m_hosterVerboseCheck, m_ed3kVerboseCheck,
                    m_usenetVerboseCheck, m_sharedFilesVerboseCheck, m_ussVerboseCheck})
        connect(c, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logBannedClientsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logRatingDescCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logSecureIdentCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logFilteredIPsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logFileSavingCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logA4AFCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logUlDlEventsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logRawSocketPacketsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logMemoryUsageCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logWebServerCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logPublicIPCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_logFakeCheckSharedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_enableIpcLogCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_showUsenetLogCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_startCoreWithConsoleCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_closeUPnPCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_portMapPcpCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_portMapNatPmpCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_portMapUPnPCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_portMapIPv6Check, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_portMapLeaseSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_fileBufferSlider, &QSlider::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_queueSizeSlider, &QSlider::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_slotRateCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_slotRateSlider, &QSlider::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_underfillSlotsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_dynUpEnabledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_dynUpMinUploadSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_dynUpPingToleranceSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_dynUpPingToleranceMsSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_dynUpRadioPercent, &QRadioButton::toggled, this, &OptionsDialog::markDirty);
    connect(m_dynUpRadioMs, &QRadioButton::toggled, this, &OptionsDialog::markDirty);
    connect(m_dynUpGoingUpSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_dynUpGoingDownSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_dynUpNumPingsSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_allocFullFileCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
#ifdef Q_OS_WIN
    connect(m_enableMiniMuleCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_sparsePartFilesCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_resolveShellLinksCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_multiUserSharingGroup, &QButtonGroup::idToggled, this, &OptionsDialog::markDirty);
#endif

    // IP filter reload button
    connect(m_reloadIPFilterBtn, &QPushButton::clicked, this, [this]() {
        if (m_ipc && m_ipc->isConnected()) {
            m_reloadIPFilterBtn->setEnabled(false);
            Ipc::IpcMessage req(Ipc::IpcMsgType::ReloadIPFilter);
            // Guarded: the dialog can close before the reply — or the failure a dropped
            // connection sends — arrives.
            m_ipc->sendRequest(std::move(req), [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
                if (!self)
                    return;
                m_reloadIPFilterBtn->setEnabled(m_ipFilterEnabledCheck->isChecked());
                if (IpcFeedback::checkIpFilterReload(resp, this, tr("IP Filter"))) {
                    auto count = resp.fieldInt(1);
                    AsyncMessageBox::information(this, tr("IP Filter"),
                        tr("IP filter reloaded: %1 entries.").arg(count));
                }
            });
        }
    });

    // Protocol obfuscation interactive logic
    connect(m_cryptLayerDisableCheck, &QCheckBox::toggled, this, [this](bool on) {
        if (on) {
            m_cryptLayerRequestedCheck->setChecked(false);
            m_cryptLayerRequiredCheck->setChecked(false);
        }
        m_cryptLayerRequestedCheck->setEnabled(!on);
        m_cryptLayerRequiredCheck->setEnabled(!on && m_cryptLayerRequestedCheck->isChecked());
        m_natTraversalStrictObfuscationCheck->setEnabled(!on);
    });
    connect(m_cryptLayerRequestedCheck, &QCheckBox::toggled, this, [this](bool on) {
        if (!on)
            m_cryptLayerRequiredCheck->setChecked(false);
        m_cryptLayerRequiredCheck->setEnabled(on);
    });

    // Proxy enable/disable logic
    connect(m_proxyEnableCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_proxyTypeCombo->setEnabled(on);
        m_proxyHostEdit->setEnabled(on);
        m_proxyPortSpin->setEnabled(on);
        m_proxyAuthCheck->setEnabled(on);
        m_proxyUserEdit->setEnabled(on && m_proxyAuthCheck->isChecked());
        m_proxyPasswordEdit->setEnabled(on && m_proxyAuthCheck->isChecked());
        m_proxyUsenetCheck->setEnabled(on);
        m_proxyDohLabel->setEnabled(on);
        m_proxyDohCombo->setEnabled(on);
        updateProxyDohRemoveButton();
    });
    connect(m_proxyAuthCheck, &QCheckBox::toggled, this, [this](bool on) {
        bool proxyOn = m_proxyEnableCheck->isChecked();
        m_proxyUserEdit->setEnabled(proxyOn && on);
        m_proxyPasswordEdit->setEnabled(proxyOn && on);
    });

    // Fit::Layout: the size below is where the dialog opens, the minimum is the layout's
    // own (sidebar + page scroll areas), so a small screen can shrink it (#234).
    // Fit::Layout, not Fit::Content --
    // the latter asks ContentScrollArea for the content's *full* height, which is the
    // 1300 px Usenet column this all exists to stop.
    // 700, not the old 640: measured against every page's preferred height, that is
    // where the scrollbar stops appearing on the ordinary ones (General 665, Web
    // Interface 674). The three list pages -- Usenet, Feeds, Indexers -- scroll, which is
    // what the scroll areas are for. First-run default only: the size the user left the
    // dialog at wins (RememberedSizeDialog), cut to the screen.
    DialogSizing::applySize(this, QSize(720, 520), QSize(800, 700),
                            DialogSizing::Fit::Layout);
}

OptionsDialog::~OptionsDialog() = default;

void OptionsDialog::selectPage(int page)
{
    // the old Feeds page: the RSS tab of Indexers/RSS
    if (page == PageFeeds) {
        page = PageIndexers;
        if (m_indexerTabs)
            m_indexerTabs->setCurrentIndex(1);
    }
    if (hasPage(page))
        m_sidebar->setCurrentItemId(page);
}

void OptionsDialog::syncColorScheme()
{
    m_initialColorScheme = theUiState.colorScheme();
    const QSignalBlocker block(m_colorSchemeCombo);   // no markDirty
    m_colorSchemeCombo->setCurrentIndex(
        std::max(0, m_colorSchemeCombo->findData(m_initialColorScheme)));
}

void OptionsDialog::done(int result)
{
    // Remember the page across every close path — OK, Cancel, Esc and the window
    // close button all route through QDialog::done(). The size: RememberedSizeDialog.
    const int page = m_sidebar->currentItemId();
    if (hasPage(page))
        theUiState.setOptionsLastPage(page);

    QDialog::done(result);
}

// ---------------------------------------------------------------------------
// Slots
// ---------------------------------------------------------------------------

void OptionsDialog::showEvent(QShowEvent* event)
{
    RememberedSizeDialog::showEvent(event);
    m_folderStatusTimer->start(0);
}

void OptionsDialog::onPageChanged(int page)
{
    if (!hasPage(page))
        return;

    m_pages->setCurrentIndex(page);

    const QString name = m_sidebar->currentItemText();
    m_pageHeader->setText(QStringLiteral("  %1").arg(name));
    updateWindowTitle();
    if (page == PageDirectories && m_folderStatusTimer)
        m_folderStatusTimer->start(0);
}

void OptionsDialog::updateWindowTitle()
{
    // MorphXT puts the whole trail in the title bar (PreferencesDlg.cpp:582); the blue
    // header bar keeps saying only where you are.
    QString title = hasPage(m_sidebar->currentItemId())
        ? tr("Options -> %1 -> %2").arg(m_sidebar->currentGroupTitle(), m_sidebar->currentItemText())
        : tr("Options");
    if (m_diskWait->waiting())
        title = tr("%1 (waiting for disk...)").arg(title);
    setWindowTitle(title);
}

void OptionsDialog::onOk()
{
    checkAndSave(true);
}

void OptionsDialog::onApply()
{
    checkAndSave(false);
}

void OptionsDialog::checkAndSave(bool close)
{
    if (m_checking)
        return;
    // macOS: a button click leaves the focus, so typed text may still be pending
    m_capacityDownloadSpin->interpretText();
    m_capacityUploadSpin->interpretText();
    if (m_folderTreeModel->walking()) {
        // "with subdirectories" still reads the disk: saving now would share the top folder only
        m_checking = true;
        m_okBtn->setEnabled(false);
        m_applyBtn->setEnabled(false);
        connect(m_folderTreeModel, &FolderTreeModel::walksDone, this, [this, close] {
            m_checking = false;
            m_okBtn->setEnabled(true);
            m_applyBtn->setEnabled(true);
            if (isVisible())
                checkAndSave(close);
        }, Qt::ConnectionType(Qt::QueuedConnection | Qt::SingleShotConnection));
        return;
    }
    validateDirectories([this, close] {
        if (!isVisible() || !m_ed3kPages->validate())
            return;   // cancelled while the disk was asked
#ifdef EMULE_HAVE_BITTORRENT
        if (!validateBtPort())
            return;
#endif
        checkNewSharedDirs([this, close] {
            if (!saveSettings()) {
                // stays open with the edits; no Apply click gets lost
                m_applyBtn->setEnabled(true);
                QMessageBox::warning(this, tr("Settings not saved"),
                    tr("The core is not connected, so changes to its settings were not saved.\n\n"
                       "They stay in this window: press OK or Apply again once the core is connected."));
                return;
            }
            if (close)
                accept();
            else
                m_applyBtn->setEnabled(false);
        });
    });
}

void OptionsDialog::markDirty()
{
    if (m_loading)
        return;
    m_applyBtn->setEnabled(true);
}

namespace {

/// The Display page's progress-bar style sample, MFC C3DPreviewControl.
class BarStylePreview : public QWidget {
public:
    explicit BarStylePreview(QWidget* parent) : QWidget(parent) { setFixedSize(34, 18); }

    void setLevel(int level)
    {
        m_level = level;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        const QRect frame = rect();
        painter.fillRect(frame, QColor(104, 104, 104));
        BarShader::fillBarRect(painter, frame.adjusted(1, 1, -1, -1), QColor(192, 192, 255),
                               m_level == 0, m_level);
    }

private:
    int m_level = 0;
};

/// Value label beside a Connection-page limit slider.
QString limitText(int kbps)
{
    return QStringLiteral("%1 KB/s").arg(kbps);
}

/// Room for @p rows of items plus the header.
///
/// Inside a scroll area every page is laid out at its layout *minimum* the moment the
/// window is too short for it, and a QTreeWidget's own minimum is a header and about one
/// row. Without a floor said out loud here, the first page that has to scroll paints its
/// list as a sliver -- worst on Directories, whose tree carries the layout's only stretch
/// factor and has no trailing addStretch() to give way instead.
enum class ListGrowth {
    Free,    ///< the list takes any slack the page has -- it *is* the page's content
    Capped,  ///< stays at @p rows: a chooser above a form, where growing only pushes
             ///< the form it belongs to off the bottom
};

void giveListRoom(QAbstractItemView* view, int rows = 5,
                  ListGrowth growth = ListGrowth::Free)
{
    if (!view)
        return;
    const int rowHeight = view->fontMetrics().height() + 6;
    int       header    = 0;
    if (const auto* tree = qobject_cast<const QTreeWidget*>(view))
        header = tree->header()->sizeHint().height();

    const int wanted = header + rows * rowHeight + 2 * view->frameWidth();
    view->setMinimumHeight(wanted);
    if (growth == ListGrowth::Capped) {
        view->setMaximumHeight(wanted);
        view->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Setup: sidebar
// ---------------------------------------------------------------------------

void OptionsDialog::setupSidebar()
{
    struct PageDef {
        Page        id;
        const char* label;
        QStyle::StandardPixmap icon;
        const char* originalIcon;  // resource path when using original eMule icons
    };

    // Grouping follows MorphXT's CPreferencesDlg::Localize() (PreferencesDlg.cpp:351),
    // with Usenet taking the slot "Mod options" held there. The order here is the
    // *sidebar's*; the Page values keep the stacked-page order, which is what lets the
    // two diverge without touching anything that persists a page index.
    static constexpr PageDef kGeneralPages[] = {
        {PageGeneral,       QT_TR_NOOP("General"),             QStyle::SP_FileDialogDetailedView, "Preferences.ico"},
        {PageDisplay,       QT_TR_NOOP("Display"),             QStyle::SP_DesktopIcon,            "Display.ico"},
        {PageConnection,    QT_TR_NOOP("Connection"),          QStyle::SP_DriveNetIcon,           "Connection.ico"},
        {PageServer,        QT_TR_NOOP("Server"),              QStyle::SP_ComputerIcon,           "Server.ico"},
        {PageDirectories,   QT_TR_NOOP("Directories"),         QStyle::SP_DirIcon,                "Folders.ico"},
        {PageFiles,         QT_TR_NOOP("Files"),               QStyle::SP_FileIcon,               "FileTypeAny.ico"},
        {PageNotifications, QT_TR_NOOP("Notifications"),       QStyle::SP_MessageBoxInformation,  "Notifications.ico"},
        {PageMessages,      QT_TR_NOOP("Messages and Comments"), QStyle::SP_MessageBoxQuestion,     "Chat.ico"},
        {PageSecurity,      QT_TR_NOOP("Security"),            QStyle::SP_CustomBase,             "Security.ico"},
    };
    static constexpr PageDef kAdvancedPages[] = {
        {PageProxy,         QT_TR_NOOP("Proxy"),               QStyle::SP_BrowserReload,          "Proxy.ico"},
        {PageIRC,           QT_TR_NOOP("IRC"),                 QStyle::SP_DialogApplyButton,      "IRC.ico"},
        {PageStatistics,    QT_TR_NOOP("Statistics"),          QStyle::SP_DialogHelpButton,       "Statistics.ico"},
        // no MFC original: PowerShare (MorphXT)
        {PageUploads,       QT_TR_NOOP("Uploads"),             QStyle::SP_ArrowUp,                "Upload.ico"},
        {PageScheduler,     QT_TR_NOOP("Scheduler"),           QStyle::SP_DialogResetButton,      "Scheduler.ico"},
        // no MFC original
        {PageAutomation,    QT_TR_NOOP("Automation"),          QStyle::SP_ComputerIcon,           "Start.ico"},
        {PageWebInterface,  QT_TR_NOOP("Web Interface"),       QStyle::SP_DriveNetIcon,           "Web.ico"},
        // indexers and feeds serve Usenet and BitTorrent alike: one page, two tabs
        {PageIndexers,      QT_TR_NOOP("Indexers/RSS"),        QStyle::SP_FileDialogContentsView, "UsenetSearch.ico"},
        // no MFC original: Sonarr/Radarr, Gluetun
        {PageIntegrations,  QT_TR_NOOP("Integrations"),        QStyle::SP_FileDialogContentsView, "FileTypeVideo.ico"},
        {PageExtended,      QT_TR_NOOP("Extended"),            QStyle::SP_DialogCancelButton,     "Tweak.ico"},
    };
    static constexpr PageDef kUsenetPages[] = {
        {PageUsenet,        QT_TR_NOOP("Usenet"),              QStyle::SP_DriveNetIcon,           "Usenet.ico"},
        {PageUsenetExtended, QT_TR_NOOP("Extended"),           QStyle::SP_DialogCancelButton,     "Tweak.ico"},
    };
    static constexpr PageDef kBitTorrentPages[] = {
        {PageBitTorrent,    QT_TR_NOOP("BitTorrent"),    QStyle::SP_DriveNetIcon,           "Torrent.ico"},
        {PageBtConnection,  QT_TR_NOOP("Connection"), QStyle::SP_DirLinkIcon,           "Connection.ico"},
        {PageBtSecurity,    QT_TR_NOOP("Security"),   QStyle::SP_CustomBase,            "Security.ico"},
        // own icon in both modes (no MFC original, no standard one)
        {PageBtI2p,         QT_TR_NOOP("I2P"),        QStyle::SP_CustomBase,            "I2P.ico"},
    };
    // no MFC original; icons of the nearest eMule pages
    static constexpr PageDef kEd3kPages[] = {
        {PageEd3k,           QT_TR_NOOP("ed3k"),       QStyle::SP_DriveNetIcon,          "Ed3k.ico"},
        {PageEd3kConnection, QT_TR_NOOP("Connection"), QStyle::SP_DirLinkIcon,           "Connection.ico"},
        // ToDo: decide how credits are used; the page is built but hidden (hasPage)
        // {PageEd3kCredits,    QT_TR_NOOP("Credits"),    QStyle::SP_DialogApplyButton,     "Rating.ico"},
        {PageEd3kAutoCredits, QT_TR_NOOP("Credits"),   QStyle::SP_DialogApplyButton,     "Rating.ico"},
        {PageEd3kHoster,     QT_TR_NOOP("Hoster"),     QStyle::SP_ArrowDown,             "Hoster.ico"},
        // only in builds with EMULE_HAVE_HOSTER_UPLOAD (hasPage)
        {PageEd3kHosterUpload, QT_TR_NOOP("Hoster Upload"), QStyle::SP_ArrowUp,          "Upload.ico"},
        {PageEd3kNames,      QT_TR_NOOP("Names"),      QStyle::SP_FileDialogContentsView, "Friends1.ico"},
        {PageEd3kFilters,    QT_TR_NOOP("Filters"),    QStyle::SP_MessageBoxWarning,     "IPFilter.ico"},
        {PageEd3kExtended,   QT_TR_NOOP("Extended"),   QStyle::SP_DialogCancelButton,    "Tweak.ico"},
        // ToDo: decide if/how selling is used; the page is built but hidden (hasPage)
        // {PageEd3kSelling,    QT_TR_NOOP("Selling"),    QStyle::SP_ArrowUp,               "Upload.ico"},
    };

    // A page added to the enum and to setupPages() but forgotten here would simply be
    // unreachable, with nothing to say so. The count catches a missing entry, the bit set
    // catches a duplicated one -- neither alone catches both.
    constexpr auto idMask = [](const auto& table) constexpr {
        std::uint64_t mask = 0;
        for (const PageDef& def : table)
            mask |= std::uint64_t{1} << unsigned(def.id);
        return mask;
    };
    // + 3: PageEd3kCredits, PageEd3kSelling hidden for now; PageFeeds is a tab of PageIndexers
    static_assert(std::size(kGeneralPages) + std::size(kAdvancedPages)
                          + std::size(kUsenetPages) + std::size(kBitTorrentPages)
                          + std::size(kEd3kPages) + 3
                      == std::size_t(PageCount),
                  "every Page must appear in a sidebar group");
    constexpr auto bit = [](Page id) constexpr { return std::uint64_t{1} << unsigned(id); };
    static_assert(PageCount < 64, "idMask holds 64 pages");
    static_assert((idMask(kGeneralPages) | idMask(kAdvancedPages) | idMask(kUsenetPages)
                   | idMask(kBitTorrentPages) | idMask(kEd3kPages) | bit(PageEd3kCredits) | bit(PageFeeds)
                   | bit(PageEd3kSelling))
                      == bit(PageCount) - 1u,
                  "every Page must appear in exactly one sidebar group");

    const bool useOriginal = thePrefs.useOriginalIcons();

    const auto fill = [this, useOriginal](const QString& title, const auto& table) {
        const int group = m_sidebar->addGroup(title);
        for (const PageDef& def : table) {
#ifndef EMULE_HAVE_HOSTER_UPLOAD
            if (def.id == PageEd3kHosterUpload)
                continue;   // not in this build
#endif
            QIcon qicon;
            if (def.id == PageBtI2p)
                qicon = i2pIcon();
            else if (useOriginal)
                qicon = skinIcon(QStringLiteral(":/icons/") + QLatin1String(def.originalIcon));
            else if (def.icon == QStyle::SP_CustomBase)
                qicon = makePadlockIcon();
            else
                qicon = style()->standardIcon(def.icon);
            m_sidebar->addItem(group, qicon, tr(def.label), int(def.id));
        }
    };

    fill(tr("General options"),  kGeneralPages);
    fill(tr("Advanced options"), kAdvancedPages);
    fill(tr("Usenet"),           kUsenetPages);
#ifdef EMULE_HAVE_BITTORRENT
    fill(tr("BitTorrent"),       kBitTorrentPages);
#endif
    // the GUI talks IPC only: shown whatever the core was built with (the page says so)
    fill(tr("ed3k"),             kEd3kPages);
}

// ---------------------------------------------------------------------------
// Setup: pages
// ---------------------------------------------------------------------------

void OptionsDialog::addPage(Page id, QWidget* page, PageScroll scroll)
{
    // The stack index *is* the Page value: UiState::optionsLastPage() and the numeric
    // --options N fallback both hand us one straight from a previous run.
    Q_ASSERT(m_pages->count() == int(id));

    SpinBoxWidth::fitAll(page);   // before the scroll area measures the page
    if (scroll == PageScroll::Self) {
        m_pages->addWidget(page);
        return;
    }

    DialogSizing::enableHeightForWidth(page);
    auto* area = new ContentScrollArea(m_pages);
    // A scroll area has no meaningful minimum width, so wrapping would drop the width
    // floor along with the height one -- and with the horizontal bar switched off, that
    // clips instead of scrolling. Keep the width this page has always asked for.
    if (page->layout())
        area->setMinimumWidth(page->layout()->totalMinimumSize().width());
    area->setWidget(page);
    m_pages->addWidget(area);
}

void OptionsDialog::setupPages()
{
    addPage(PageGeneral,       createGeneralPage());
    addPage(PageDisplay,       createDisplayPage());
    addPage(PageConnection,    createConnectionPage());
    addPage(PageProxy,         createProxyPage());
    addPage(PageServer,        createServerPage());
    addPage(PageDirectories,   createDirectoriesPage());
    addPage(PageFiles,         createFilesPage());
    addPage(PageNotifications, createNotificationsPage());
    addPage(PageStatistics,    createStatisticsPage());
    addPage(PageIRC,           createIRCPage());
    addPage(PageMessages,      createMessagesPage());
    addPage(PageSecurity,      createSecurityPage());
    addPage(PageScheduler,     createSchedulerPage());
    addPage(PageWebInterface,  createWebInterfacePage());

    // Usenet — news server accounts (NNTP). The account form scrolls on its own, so the
    // enable row stays put; also builds m_usenetExtendedPage (added last).
    addPage(PageUsenet,        createUsenetPage(), PageScroll::Self);

    // Indexers/RSS: two tabs that scroll on their own (as Usenet)
    addPage(PageIndexers,      createIndexersRssPage(), PageScroll::Self);
    addPage(PageFeeds,         new QWidget(this));   // slot only: the feeds are a tab of PageIndexers

    // Extended keeps its own scroll area: the red warning and the two sliders are
    // deliberately outside it, and a wrapper here would scroll them away.
    addPage(PageExtended,      createExtendedPage(), PageScroll::Self);
#ifdef EMULE_HAVE_BITTORRENT
    // Last pages: leaving them out shifts no other index
    addPage(PageBitTorrent,    createBitTorrentPage());
    addPage(PageBtConnection,  createBtConnectionPage());
#else
    // empty slots keep the ed3k indices; not in the sidebar (hasPage)
    addPage(PageBitTorrent,    new QWidget(this));
    addPage(PageBtConnection,  new QWidget(this));
#endif
    // ed3k group: its own file (Ed3kOptionsPages)
    m_ed3kPages = new Ed3kOptionsPages(m_ipc, this);
    addPage(PageEd3k,           m_ed3kPages->generalPage());
    addPage(PageEd3kConnection, m_ed3kPages->connectionPage());
    addPage(PageEd3kCredits,    m_ed3kPages->creditsPage());   // not in the sidebar (hasPage)
    addPage(PageEd3kHoster,     m_ed3kPages->hosterPage(), PageScroll::Self);   // tabs scroll
    addPage(PageEd3kNames,      m_ed3kPages->namesPage());
    addPage(PageEd3kFilters,    m_ed3kPages->filtersPage());
    addPage(PageEd3kAutoCredits, m_ed3kPages->autoCreditsPage());
    addPage(PageEd3kSelling,    m_ed3kPages->sellingPage());   // not in the sidebar (hasPage)
#ifdef EMULE_HAVE_BITTORRENT
    // after the ed3k pages: stored indices stay put
    m_btI2pPage = new BtI2pPage(m_ipc, this);
    connect(m_btI2pPage, &BtI2pPage::changed, this, &OptionsDialog::markDirty);
    addPage(PageBtI2p,          m_btI2pPage);
#else
    addPage(PageBtI2p,          new QWidget(this));
#endif
    addPage(PageEd3kExtended,   m_ed3kPages->extendedPage());
    m_integrationsPage = new IntegrationsPage(m_ipc, this);
    connect(m_integrationsPage, &IntegrationsPage::changed, this, &OptionsDialog::markDirty);
    addPage(PageIntegrations,   m_integrationsPage);
    addPage(PageUsenetExtended, m_usenetExtendedPage);   // built by createUsenetPage()
    m_uploadsPage = new UploadsPage(this);
    connect(m_uploadsPage, &UploadsPage::changed, this, &OptionsDialog::markDirty);
    addPage(PageUploads,        m_uploadsPage);
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    m_hosterUploadPage = new Ed3kHosterUploadPage(m_ipc, this);
    connect(m_hosterUploadPage, &Ed3kHosterUploadPage::changed, this, &OptionsDialog::markDirty);
    addPage(PageEd3kHosterUpload, m_hosterUploadPage);
#else
    addPage(PageEd3kHosterUpload, new QWidget(this));   // empty slot, not in the sidebar (hasPage)
#endif
#ifdef EMULE_HAVE_BITTORRENT
    m_btSecurityPage = new BtSecurityPage(m_ipc, this);
    connect(m_btSecurityPage, &BtSecurityPage::changed, this, &OptionsDialog::markDirty);
    addPage(PageBtSecurity,     m_btSecurityPage);
#else
    addPage(PageBtSecurity,     new QWidget(this));
#endif
    m_automationPage = new AutomationPage(!m_ipc || m_ipc->isLocalConnection(), this);
    connect(m_automationPage, &AutomationPage::changed, this, &OptionsDialog::markDirty);
    addPage(PageAutomation,     m_automationPage);
    connect(m_ed3kPages, &Ed3kOptionsPages::changed, this, &OptionsDialog::markDirty);
    // single transfer mode (ed3k only): greyed while ed3k or the network is off
    for (QCheckBox* check : {m_ed3kPages->nodeEnabledCheck(), m_usenetEnabledCheck, m_btEnabledCheck})
        if (check)
            connect(check, &QCheckBox::toggled, this, &OptionsDialog::updateSingleTransferChecks);
    updateSingleTransferChecks();
    connect(m_ed3kPages, &Ed3kOptionsPages::portsJoined, this, [this](int port) {
        // applied by the core already: the fields follow
        m_udpPortSpin->setValue(port);
        setUdpOff(false);
        setPortsJoined(true);
    });
    connect(m_tcpPortSpin, &QSpinBox::valueChanged, m_ed3kPages, &Ed3kOptionsPages::setJoinedPort);
    connect(m_ed3kPages, &Ed3kOptionsPages::showPage, this, [this](QWidget* page) {
        for (int i = PageEd3k; i < PageCount; ++i) {
            if (m_pages->widget(i)->isAncestorOf(page) || m_pages->widget(i) == page) {
                selectPage(i);
                break;
            }
        }
    });
}

void OptionsDialog::setupButtons()
{
    // Buttons are set up in the constructor layout section.
}

// ---------------------------------------------------------------------------
// General page — matches MFC "Options General.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createGeneralPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    // --- User Name group ---
    auto* nameGroup = new QGroupBox(tr("User Name"), page);
    auto* nameLayout = new QHBoxLayout(nameGroup);
    m_nickEdit = new QLineEdit(nameGroup);
    m_nickEdit->setMaxLength(50);
    nameLayout->addWidget(m_nickEdit);
    layout->addWidget(nameGroup);

    // --- Language group ---
    auto* langGroup = new QGroupBox(tr("Language"), page);
    auto* langLayout = new QHBoxLayout(langGroup);
    m_langCombo = new QComboBox(langGroup);
    m_langCombo->addItem(tr("System Default"), QString{});
    m_langCombo->addItem(QStringLiteral("English (United States)"), QStringLiteral("en_US"));

    // Every candidate directory, not just the first with any: main() picks one
    // directory to load from, but the combo offers the union of what all of them hold.
    const QList<eMule::AppLanguage> languages = eMule::AppConfig::availableLanguages(
        eMule::AppConfig::langCandidates(QCoreApplication::applicationDirPath()));
    for (const auto& lang : languages)
        m_langCombo->addItem(lang.label, lang.code);

    langLayout->addWidget(m_langCombo);
    layout->addWidget(langGroup);

    // --- Miscellaneous group ---
    auto* miscGroup = new QGroupBox(tr("Miscellaneous"), page);
    auto* miscLayout = new QVBoxLayout(miscGroup);

    m_bringToFrontCheck = new QCheckBox(tr("Bring to front on link click"), miscGroup);
    miscLayout->addWidget(m_bringToFrontCheck);

    m_promptOnExitCheck = new QCheckBox(tr("Prompt on exit"), miscGroup);
    miscLayout->addWidget(m_promptOnExitCheck);

    m_enableOnlineSigCheck = new QCheckBox(tr("Enable online signature"), miscGroup);
    miscLayout->addWidget(m_enableOnlineSigCheck);

#ifdef Q_OS_WIN
    m_enableMiniMuleCheck = new QCheckBox(tr("Enable MiniMule"), miscGroup);
    miscLayout->addWidget(m_enableMiniMuleCheck);
#endif

    m_preventStandbyCheck = new QCheckBox(tr("Prevent standby mode while running"), miscGroup);
    miscLayout->addWidget(m_preventStandbyCheck);

#ifndef Q_OS_MACOS
    // Button row
    auto* miscBtnLayout = new QHBoxLayout;
#endif
#ifdef Q_OS_MACOS
    // no MFC original to match here, and LaunchServices can give the scheme back
    m_associateEd2kCheck = new QCheckBox(tr("Open eD2K and ed3k links with eMule Qt"), miscGroup);
    m_associateEd2kCheck->setToolTip(
        tr("Makes eMule Qt the default app for ed2k:// and ed3k: links and .emulecollection files. Turning it off "
           "hands them to another app that opens them, if there is one."));
    miscLayout->addWidget(m_associateEd2kCheck);
    connect(m_associateEd2kCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
#else
    auto* ed2kLinksBtn = new QPushButton(tr("Handle eD2K Links"), miscGroup);
    ed2kLinksBtn->setToolTip(tr("Makes eMule Qt the handler for ed2k:// and ed3k: links and .emulecollection files."));
    connect(ed2kLinksBtn, &QPushButton::clicked, this, [] {
        eMule::registerEd2kUrlScheme();
    });
    miscBtnLayout->addWidget(ed2kLinksBtn);
    miscBtnLayout->addStretch();
    miscLayout->addLayout(miscBtnLayout);

    // the wizard's switch (#373); read on exit, so nothing is claimed or given up now
    m_portableCheck = new QCheckBox(tr("Portable mode"), miscGroup);
    m_portableCheck->setObjectName(QStringLiteral("optionsPortable"));
    m_portableCheck->setToolTip(
        tr("Opens links and files with eMule Qt only while it is running. Their registration with "
           "the system is removed on exit and made again at the next start."));
    m_portableCheck->setChecked(theUiState.portableMode());
    miscLayout->addWidget(m_portableCheck);
    connect(m_portableCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
#endif
    // #116: skip the confirmation for clicked links; only matters while eMule Qt takes them
    m_addLinksDirectCheck = new QCheckBox(tr("Add clicked links without asking"), miscGroup);
    m_addLinksDirectCheck->setToolTip(
        tr("Adds a clicked ed2k://, ed3k: file or magnet link to the downloads at once, without the "
           "confirmation window, and leaves eMule Qt in the background."));
    miscLayout->addWidget(m_addLinksDirectCheck);
    connect(m_addLinksDirectCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
#ifdef Q_OS_MACOS
    // was: connect(m_associateEd2kCheck, &QCheckBox::toggled, m_addLinksDirectCheck, &QWidget::setEnabled);
    connect(m_associateEd2kCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_addLinksDirectCheck->setEnabled(on || (m_associateTorrentCheck && m_associateTorrentCheck->isChecked()));
    });
#endif

    layout->addWidget(miscGroup);

    // --- Startup group ---
    auto* startupGroup = new QGroupBox(tr("Startup"), page);
    auto* startupLayout = new QVBoxLayout(startupGroup);

    auto* versionCheckRow = new QHBoxLayout;
    m_versionCheckBox = new QCheckBox(tr("Check for new version"), startupGroup);
    m_versionCheckBox->setToolTip(tr("When off, eMule Qt never checks by itself, not even for a "
                                     "required update. You can still check from the Tools menu."));
    versionCheckRow->addWidget(m_versionCheckBox);
    m_versionCheckDaysSpin = new QSpinBox(startupGroup);
    m_versionCheckDaysSpin->setRange(1, 14);
    m_versionCheckDaysSpin->setSuffix(tr(" Days"));
    versionCheckRow->addWidget(m_versionCheckDaysSpin);
    versionCheckRow->addStretch();
    connect(m_versionCheckBox, &QCheckBox::toggled,
            m_versionCheckDaysSpin, &QWidget::setEnabled);
    startupLayout->addLayout(versionCheckRow);

    m_showSplashCheck = new QCheckBox(tr("Show splash screen"), startupGroup);
    startupLayout->addWidget(m_showSplashCheck);

    m_startMinimizedCheck = new QCheckBox(tr("Start minimized"), startupGroup);
    startupLayout->addWidget(m_startMinimizedCheck);

    m_startWithOSCheck = new QCheckBox(
#ifdef Q_OS_MACOS
        tr("Start with macOS")
#elif defined(Q_OS_WIN)
        tr("Start with Windows")
#else
        tr("Start with system")
#endif
        , startupGroup);
    startupLayout->addWidget(m_startWithOSCheck);

    layout->addWidget(startupGroup);

    // --- Core group ---
    auto* coreGroup = new QGroupBox(tr("Core"), page);
    auto* coreLayout = new QFormLayout(coreGroup);
    // macOS keeps fields at their size hint: too short for the token
    coreLayout->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

    // The core this GUI uses now, and whether it stops with the GUI (#106).
    // Acts at once, like Shutdown below: runtime state, not a preference.
    auto* attachLabel = new QLabel(coreGroup);
    attachLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto* attachBtn = new QPushButton(coreGroup);
    auto* attachRow = new QHBoxLayout;
    attachRow->addWidget(attachLabel, 1);
    attachRow->addWidget(attachBtn, 0, Qt::AlignTop);
    coreLayout->addRow(tr("Running:"), attachRow);
    const auto refreshAttach = [attachLabel, attachBtn] {
        const auto& attach = CoreAttachment::instance();
        attachLabel->setText(attach.locationText() + u'\n' + attach.exitText());
        attachBtn->setText(attach.stopsOnExit() ? tr("Detach") : tr("Attach"));
        attachBtn->setToolTip(attach.stopsOnExit()
            ? tr("Keep the core running when the GUI closes")
            : tr("Stop the core when the GUI closes"));
        attachBtn->setVisible(attach.canToggle());
    };
    refreshAttach();
    connect(&CoreAttachment::instance(), &CoreAttachment::changed, attachLabel, refreshAttach);
    connect(attachBtn, &QPushButton::clicked, this, [this] {
        CoreAttachment::instance().toggle();
        markDirty();   // a remote address below is kept only while detached: Apply again
    });

    m_coreAddressEdit = new QLineEdit(coreGroup);
    m_coreAddressEdit->setPlaceholderText(QStringLiteral("127.0.0.1"));
    coreLayout->addRow(tr("Address:"), m_coreAddressEdit);

    m_corePortSpin = new QSpinBox(coreGroup);
    m_corePortSpin->setRange(1, 65535);
    coreLayout->addRow(tr("Port:"), m_corePortSpin);

    m_coreTokenEdit = new QLineEdit(coreGroup);
    m_coreTokenEdit->setPlaceholderText(tr("authentication token"));
    coreLayout->addRow(tr("Token:"), m_coreTokenEdit);

    // Remote cores' TLS certificates, pinned on first connect
    auto* trustedCores = new ListTreeWidget(coreGroup);
    trustedCores->setColumnCount(3);
    trustedCores->setHeaderLabels({tr("Core"), tr("Certificate (SHA-256)"), tr("First Seen")});
    trustedCores->bindColumns(QStringLiteral("trustedCores"));
    m_trustedCoresTree = trustedCores;
    m_trustedCoresTree->setRootIsDecorated(false);
    m_trustedCoresTree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_trustedCoresTree->setMaximumHeight(90);
    // after the restore: the certificate takes the spare width
    m_trustedCoresTree->header()->setStretchLastSection(false);
    m_trustedCoresTree->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    auto* removeCoreBtn = new QPushButton(tr("Remove"), coreGroup);
    removeCoreBtn->setEnabled(false);
    connect(m_trustedCoresTree, &QTreeWidget::itemSelectionChanged, removeCoreBtn,
            [this, removeCoreBtn] {
                removeCoreBtn->setEnabled(!m_trustedCoresTree->selectedItems().isEmpty());
            });
    connect(removeCoreBtn, &QPushButton::clicked, this, [this] {
        const auto items = m_trustedCoresTree->selectedItems();
        for (QTreeWidgetItem* item : items) {
            m_trustedCoresRemoved.append(item->text(0));
            delete item;
        }
        markDirty();
    });
    auto* trustedRow = new QHBoxLayout;
    trustedRow->addWidget(m_trustedCoresTree, 1);
    trustedRow->addWidget(removeCoreBtn, 0, Qt::AlignTop);
    coreLayout->addRow(tr("Trusted cores:"), trustedRow);

    // Phones of the qDonkey app paired with this core (ed3k tunnel); removals on Apply
    m_tunnelPeersTree = new ListTreeWidget(coreGroup);
    m_tunnelPeersTree->setColumnCount(2);
    m_tunnelPeersTree->setHeaderLabels({tr("Phone"), tr("ed3k Node ID")});
    static_cast<ListTreeWidget*>(m_tunnelPeersTree)->bindColumns(QStringLiteral("tunnelPeers"));
    m_tunnelPeersTree->setRootIsDecorated(false);
    m_tunnelPeersTree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tunnelPeersTree->setMaximumHeight(90);
    m_tunnelPeersTree->header()->setStretchLastSection(false);
    m_tunnelPeersTree->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_tunnelPeersTree->setToolTip(tr("Phones that reach this core over the ed3k tunnel without a port forward"));
    auto* removePhoneBtn = new QPushButton(tr("Remove"), coreGroup);
    removePhoneBtn->setEnabled(false);
    connect(m_tunnelPeersTree, &QTreeWidget::itemSelectionChanged, removePhoneBtn,
            [this, removePhoneBtn] {
                removePhoneBtn->setEnabled(!m_tunnelPeersTree->selectedItems().isEmpty());
            });
    connect(removePhoneBtn, &QPushButton::clicked, this, [this] {
        const auto items = m_tunnelPeersTree->selectedItems();
        for (QTreeWidgetItem* item : items) {
            m_tunnelPeersRemoved.append(item->data(1, Qt::UserRole).toString());
            delete item;
        }
        markDirty();
    });
    auto* phonesRow = new QHBoxLayout;
    phonesRow->addWidget(m_tunnelPeersTree, 1);
    phonesRow->addWidget(removePhoneBtn, 0, Qt::AlignTop);
    coreLayout->addRow(tr("Paired phones:"), phonesRow);

    auto* coreNote = new QLabel(tr("Changes require a restart to take effect."), coreGroup);
    coreNote->setStyleSheet(QStringLiteral("color: gray; font-style: italic;"));
    coreLayout->addRow(coreNote);

    m_shutdownCoreBtn = new QPushButton(tr("Shutdown eMule Core"), coreGroup);
    auto* connectScriptBtn = new QPushButton(tr("Create Connect Script..."), coreGroup);
    connectScriptBtn->setToolTip(
        tr("Save a script that starts eMule Qt on another computer, connected to this core"));
    connect(connectScriptBtn, &QPushButton::clicked, this, &OptionsDialog::createConnectScript);
    auto* shutdownBtnLayout = new QHBoxLayout;
    shutdownBtnLayout->addWidget(m_shutdownCoreBtn);
    shutdownBtnLayout->addWidget(connectScriptBtn);
    auto* pairPhoneBtn = new QPushButton(tr("Pair Phone..."), coreGroup);
    pairPhoneBtn->setToolTip(tr("Show a QR code the qDonkey phone app scans to reach this core"));
    connect(pairPhoneBtn, &QPushButton::clicked, this, &OptionsDialog::pairPhone);
    shutdownBtnLayout->addWidget(pairPhoneBtn);
    shutdownBtnLayout->addStretch();
    coreLayout->addRow(shutdownBtnLayout);

    connect(m_shutdownCoreBtn, &QPushButton::clicked, this, [this] {
        auto result = QMessageBox::warning(
            this,
            tr("Shutdown eMule Core"),
            tr("This will shut down both the eMule Core and the GUI.\n\n"
               "Are you sure you want to continue?"),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
        if (result != QMessageBox::Yes)
            return;
        if (m_ipc) {
            m_ipc->sendShutdown();
            QApplication::quit();
        }
    });

    layout->addWidget(coreGroup);

    layout->addStretch();
    return page;
}

// ---------------------------------------------------------------------------
// Display page — matches MFC "Options Display.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createDisplayPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    // --- Progressbar style row ---
    auto* progressRow = new QHBoxLayout;
    progressRow->addWidget(new QLabel(tr("Progressbar style"), page));
    auto* preview = new BarStylePreview(page);
    progressRow->addWidget(preview);
    progressRow->addWidget(new QLabel(tr("flat"), page));
    m_depth3DSlider = new QSlider(Qt::Horizontal, page);
    m_depth3DSlider->setRange(0, 5);
    m_depth3DSlider->setTickPosition(QSlider::TicksBelow);
    m_depth3DSlider->setTickInterval(1);
    connect(m_depth3DSlider, &QSlider::valueChanged, preview, &BarStylePreview::setLevel);
    progressRow->addWidget(m_depth3DSlider);
    progressRow->addWidget(new QLabel(tr("round"), page));
    layout->addLayout(progressRow);

    // --- Tooltip delay row ---
    auto* tooltipRow = new QHBoxLayout;
    tooltipRow->addStretch();
    tooltipRow->addWidget(new QLabel(tr("Tooltip delay time [sec.]"), page));
    m_tooltipDelaySpin = new QSpinBox(page);
    m_tooltipDelaySpin->setRange(0, 32);
    tooltipRow->addWidget(m_tooltipDelaySpin);
    layout->addLayout(tooltipRow);

    // --- 8 checkboxes (no group box) ---
    // Tray trio as in qBittorrent: the two below only act while the icon is shown
    m_showTrayIconCheck = new QCheckBox(tr("Show icon in system tray"), page);
    m_showTrayIconCheck->setToolTip(tr("Off: no tray icon and no tray pop-up notifications."));
    layout->addWidget(m_showTrayIconCheck);
    auto* trayIndent = new QVBoxLayout;
    trayIndent->setContentsMargins(20, 0, 0, 0);
    m_minimizeToTrayCheck = new QCheckBox(tr("Minimize to system tray"), page);
    trayIndent->addWidget(m_minimizeToTrayCheck);
    m_closeToTrayCheck = new QCheckBox(tr("Close to system tray"), page);
    m_closeToTrayCheck->setToolTip(
        tr("The window's close button hides eMule to the tray. Exit in the tray menu still quits."));
    trayIndent->addWidget(m_closeToTrayCheck);
    layout->addLayout(trayIndent);
    connect(m_showTrayIconCheck, &QCheckBox::toggled, m_minimizeToTrayCheck, &QWidget::setEnabled);
    connect(m_showTrayIconCheck, &QCheckBox::toggled, m_closeToTrayCheck, &QWidget::setEnabled);
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        m_showTrayIconCheck->setEnabled(false);
        m_showTrayIconCheck->setToolTip(tr("This desktop has no system tray."));
    }

    m_transferDoubleClickCheck = new QCheckBox(tr("Download list double-click to expand"), page);
    layout->addWidget(m_transferDoubleClickCheck);

    m_showDwlPercentageCheck = new QCheckBox(tr("Show percentage of download completion in progressbar"), page);
    layout->addWidget(m_showDwlPercentageCheck);

    // index = Preferences::downloadBarMode()
    auto* barModeRow = new QHBoxLayout;
    barModeRow->addWidget(new QLabel(tr("Download progress bar"), page));
    m_downloadBarModeCombo = new QComboBox(page);
    m_downloadBarModeCombo->addItem(tr("Chunks (eMule standard)"));
    m_downloadBarModeCombo->setItemData(0,
        tr("Shows which data you have, missing data coloured by how many sources offer it, "
           "pending requests in yellow, and the completion line on top."), Qt::ToolTipRole);
    m_downloadBarModeCombo->addItem(tr("Chunks with unfinished parts and part boundaries"));
    m_downloadBarModeCombo->setItemData(1,
        tr("As the standard bar, plus the data already downloaded in incomplete parts (green "
           "while being requested, grey otherwise) and a mark at every part boundary on the "
           "completion line."), Qt::ToolTipRole);
    m_downloadBarModeCombo->addItem(tr("Simple progress bar"));
    m_downloadBarModeCombo->setItemData(2,
        tr("One plain bar filled up to the completed percentage, without chunk details."),
        Qt::ToolTipRole);
    barModeRow->addWidget(m_downloadBarModeCombo);
    barModeRow->addStretch();
    layout->addLayout(barModeRow);

    m_simpleUploadBarCheck = new QCheckBox(tr("Simple upload progress bar with percentage"), page);
    m_simpleUploadBarCheck->setToolTip(
        tr("Obtained Parts of uploading and queued clients: one plain bar filled from left to right "
           "up to the share of the file the client has, without chunk details."));
    layout->addWidget(m_simpleUploadBarCheck);

    m_showNetworkNamesCheck = new QCheckBox(tr("Show network names instead of icons"), page);
    m_showNetworkNamesCheck->setToolTip(
        tr("The Networks column of all lists names the networks. Off: it shows their icons, "
           "the names are in the tooltip."));
    layout->addWidget(m_showNetworkNamesCheck);

    // index = DateFormatMode; item texts get a sample in refreshDateFormatSamples() (#250)
    auto* dateFormatRow = new QHBoxLayout;
    dateFormatRow->addWidget(new QLabel(tr("Date format"), page));
    m_dateFormatCombo = new QComboBox(page);
    for (int i = 0; i < 3; ++i)
        m_dateFormatCombo->addItem(QString{});
    m_dateFormatCombo->setItemData(0, tr("As set in the region settings of the operating system."), Qt::ToolTipRole);
    m_dateFormatCombo->setItemData(1, tr("The usual format of the language chosen on the General page."), Qt::ToolTipRole);
    m_dateFormatCombo->setItemData(2, tr("Year-month-day and 24-hour time, the same in every language."), Qt::ToolTipRole);
    dateFormatRow->addWidget(m_dateFormatCombo);
    dateFormatRow->addStretch();
    layout->addLayout(dateFormatRow);

    // MorphXT "Show downloading files in bold" (PPgMorph); MFC INI only
    m_showActiveDownloadsBoldCheck = new QCheckBox(tr("Show active downloads in bold"), page);
    m_showActiveDownloadsBoldCheck->setToolTip(
        tr("Downloads that are receiving data, and the sources sending it, are drawn in bold. "
           "A source listed under another file (A4AF) is bold too while it transfers. "
           "The connected server and the selected category tab are bold as well."));
    layout->addWidget(m_showActiveDownloadsBoldCheck);

    m_showRatesInTitleCheck = new QCheckBox(tr("Show transfer rates on title"), page);
    layout->addWidget(m_showRatesInTitleCheck);

    m_showStatusBarFreeSpaceCheck = new QCheckBox(tr("Show free disk space in status bar"), page);
    m_showStatusBarFreeSpaceCheck->setToolTip(
        tr("Free space of the save folder of the current window: the torrent folder in Torrents, "
           "the Usenet and hoster targets in theirs, the incoming folder everywhere else."));
    layout->addWidget(m_showStatusBarFreeSpaceCheck);

    m_showStatusBarSessionTotalsCheck = new QCheckBox(tr("Show session transfer totals in status bar"), page);
    m_showStatusBarSessionTotalsCheck->setToolTip(
        tr("Data downloaded and uploaded since the core started, all networks together. "
           "The tooltip splits it by network."));
    layout->addWidget(m_showStatusBarSessionTotalsCheck);

    m_showCatTabInfosCheck = new QCheckBox(tr("Show download info on category tabs"), page);
    layout->addWidget(m_showCatTabInfosCheck);

    // As qBittorrent's category list, once the tabs get too many
    auto* categoryListRow = new QHBoxLayout;
    m_categoryListCheck = new QCheckBox(tr("Drop-down list of categories, when there are more than:"), page);
    m_categoryListCheck->setToolTip(
        tr("The first categories stay tabs, a button beside them lists all of them with their number "
           "of files. In every window with categories. Off: each category has a tab."));
    categoryListRow->addWidget(m_categoryListCheck);
    m_categoryTabLimitSpin = new QSpinBox(page);
    m_categoryTabLimitSpin->setRange(1, kMaxCategories);
    categoryListRow->addWidget(m_categoryTabLimitSpin);
    categoryListRow->addStretch();
    layout->addLayout(categoryListRow);
    connect(m_categoryListCheck, &QCheckBox::toggled, m_categoryTabLimitSpin, &QWidget::setEnabled);

    auto* categoryGroupsRow = new QHBoxLayout;
    categoryGroupsRow->setContentsMargins(20, 0, 0, 0);
    m_categoryListGroupsCheck = new QCheckBox(tr("Group categories by name in the drop-down list"), page);
    m_categoryListGroupsCheck->setToolTip(
        tr("Categories named like \"TV/Anime\", \"TV - Anime\" or \"TV: Anime\" are listed indented below "
           "\"TV\". Only the list looks different, the categories stay as they are."));
    categoryGroupsRow->addWidget(m_categoryListGroupsCheck);
    layout->addLayout(categoryGroupsRow);
    connect(m_categoryListCheck, &QCheckBox::toggled, m_categoryListGroupsCheck, &QWidget::setEnabled);

    m_autoRemoveFinishedCheck = new QCheckBox(tr("Auto clear completed downloads"), page);
    layout->addWidget(m_autoRemoveFinishedCheck);

    m_showTransToolbarCheck = new QCheckBox(tr("Show additional toolbar on Transfers window"), page);
    layout->addWidget(m_showTransToolbarCheck);

    // A row of state filter buttons above each list
    auto* statusFilterRow = new QHBoxLayout;
    statusFilterRow->addWidget(new QLabel(tr("Show status filter row:"), page));
    m_downloadStatusFilterCheck = new QCheckBox(tr("Downloads"), page);
    m_downloadStatusFilterCheck->setToolTip(tr("Filter buttons above the download list of the Transfers window"));
    statusFilterRow->addWidget(m_downloadStatusFilterCheck);
    m_torrentStatusFilterCheck = new QCheckBox(tr("Torrents"), page);
    statusFilterRow->addWidget(m_torrentStatusFilterCheck);
    m_hosterStatusFilterCheck = new QCheckBox(tr("Hoster"), page);
    statusFilterRow->addWidget(m_hosterStatusFilterCheck);
#ifndef EMULE_HAVE_BITTORRENT
    m_torrentStatusFilterCheck->hide();
#endif
#ifndef EMULE_HAVE_HOSTER_JD
    m_hosterStatusFilterCheck->hide();
#endif
    statusFilterRow->addStretch();
    layout->addLayout(statusFilterRow);

    m_downloadSortHistoryCheck = new QCheckBox(tr("Sort history in download list (3 levels)"), page);
    m_downloadSortHistoryCheck->setToolTip(
        tr("The two columns sorted before break ties of the current one: click Progress, Remaining, "
           "then Status to sort by status, then remaining time, then progress"));
    layout->addWidget(m_downloadSortHistoryCheck);

    m_showSpeedGraphCheck = new QCheckBox(tr("Show speed graph in toolbar"), page);
    layout->addWidget(m_showSpeedGraphCheck);

    auto* graphTimeRow = new QHBoxLayout;
    graphTimeRow->addSpacing(20);
    graphTimeRow->addWidget(new QLabel(tr("Speed graph time range (minutes):"), page));
    m_speedGraphTimeSpin = new QSpinBox(page);
    m_speedGraphTimeSpin->setRange(1, 60);
    graphTimeRow->addWidget(m_speedGraphTimeSpin);
    graphTimeRow->addStretch();
    layout->addLayout(graphTimeRow);

    m_storeSearchesCheck = new QCheckBox(tr("Remember open searches between restarts"), page);
    layout->addWidget(m_storeSearchesCheck);

    // MFC "Enable Win7 taskbar stuff" (IDC_WIN7TASKBARGOODIES)
#ifdef Q_OS_MACOS
    m_showTaskbarProgressCheck = new QCheckBox(tr("Show download progress on the Dock icon"), page);
#else
    m_showTaskbarProgressCheck = new QCheckBox(tr("Show download progress on the taskbar button"), page);
#endif
    layout->addWidget(m_showTaskbarProgressCheck);

    m_useOriginalIconsCheck = new QCheckBox(tr("Use original eMule icons"), page);
    layout->addWidget(m_useOriginalIconsCheck);

    m_systemFileIconsCheck = new QCheckBox(tr("Show the system's icons for files"), page);
    m_systemFileIconsCheck->setToolTip(
        tr("Files in lists get the icon of the program that opens them. A skin's own file icons take priority."));
    layout->addWidget(m_systemFileIconsCheck);

    m_showExtControlsCheck = new QCheckBox(tr("Show more controls (advanced mode controls)"), page);
    m_showExtControlsCheck->setToolTip(
        tr("Shows advanced entries in context menus and extra details in lists."));
    layout->addWidget(m_showExtControlsCheck);

    // --- Country flags (MorphXT IP2Country, GeoLite2 / DB-IP database) ---
    auto* geoGroup = new QGroupBox(tr("Country flags (IP2Country)"), page);
    auto* geoGrid = new QGridLayout(geoGroup);
    m_showCountryFlagsCheck = new QCheckBox(tr("Show country flags"), geoGroup);
    geoGrid->addWidget(m_showCountryFlagsCheck, 0, 0, 1, 4);

    // Order = GeoIpSource values; MaxMind stays first and default (#100)
    geoGrid->addWidget(new QLabel(tr("Database source:"), geoGroup), 1, 0);
    m_geoIpSourceCombo = new QComboBox(geoGroup);
    m_geoIpSourceCombo->addItem(tr("MaxMind GeoLite2 (free account)"), 0);
    m_geoIpSourceCombo->addItem(tr("DB-IP Country Lite (no account)"), 1);
    geoGrid->addWidget(m_geoIpSourceCombo, 1, 1, 1, 3);

    m_geoIpAccountLabel = new QLabel(tr("MaxMind account ID:"), geoGroup);
    geoGrid->addWidget(m_geoIpAccountLabel, 2, 0);
    m_geoIpAccountEdit = new QLineEdit(geoGroup);
    geoGrid->addWidget(m_geoIpAccountEdit, 2, 1);
    m_geoIpLicenseLabel = new QLabel(tr("License key:"), geoGroup);
    geoGrid->addWidget(m_geoIpLicenseLabel, 2, 2);
    m_geoIpLicenseEdit = new QLineEdit(geoGroup);
    m_geoIpLicenseEdit->setEchoMode(QLineEdit::Password);
    geoGrid->addWidget(m_geoIpLicenseEdit, 2, 3);

    m_geoIpAutoUpdateCheck = new QCheckBox(tr("Update the database weekly"), geoGroup);
    geoGrid->addWidget(m_geoIpAutoUpdateCheck, 3, 0, 1, 2);
    m_geoIpUpdateBtn = new QPushButton(tr("Update now"), geoGroup);
    geoGrid->addWidget(m_geoIpUpdateBtn, 3, 3);

    m_geoIpStatusLabel = new QLabel(geoGroup);
    m_geoIpStatusLabel->setWordWrap(true);
    geoGrid->addWidget(m_geoIpStatusLabel, 4, 0, 1, 4);
    m_geoIpInfoLabel = new QLabel(geoGroup);
    m_geoIpInfoLabel->setWordWrap(true);
    m_geoIpInfoLabel->setOpenExternalLinks(true);
    m_geoIpInfoLabel->setStyleSheet(QStringLiteral("color: gray;"));
    geoGrid->addWidget(m_geoIpInfoLabel, 5, 0, 1, 4);
    geoGrid->setColumnStretch(1, 1);
    geoGrid->setColumnStretch(3, 1);
    connect(m_geoIpUpdateBtn, &QPushButton::clicked, this, &OptionsDialog::updateGeoIpNow);
    connect(m_geoIpSourceCombo, &QComboBox::currentIndexChanged, this,
            &OptionsDialog::updateGeoIpSourceUi);
    updateGeoIpSourceUi();
    layout->addWidget(geoGroup);

    // --- Save CPU & Memory Usage group ---
    auto* cpuGroup = new QGroupBox(tr("Save CPU && Memory Usage"), page);
    auto* cpuLayout = new QVBoxLayout(cpuGroup);
    m_disableKnownClientListCheck = new QCheckBox(tr("Disable Known Clients list"), cpuGroup);
    cpuLayout->addWidget(m_disableKnownClientListCheck);
    m_disableQueueListCheck = new QCheckBox(tr("Disable Queue list"), cpuGroup);
    cpuLayout->addWidget(m_disableQueueListCheck);
    layout->addWidget(cpuGroup);

    // --- Appearance group (not in MFC, issue #18) ---
    auto* appearanceGroup = new QGroupBox(tr("Appearance"), page);
    auto* appearanceGrid = new QGridLayout(appearanceGroup);
    appearanceGrid->addWidget(new QLabel(tr("Theme:"), appearanceGroup), 0, 0);
    m_colorSchemeCombo = new QComboBox(appearanceGroup);
    m_colorSchemeCombo->addItem(tr("System default"), static_cast<int>(ThemeChoice::System));
    m_colorSchemeCombo->addItem(tr("Light"), static_cast<int>(ThemeChoice::Light));
    m_colorSchemeCombo->addItem(tr("Dark"), static_cast<int>(ThemeChoice::Dark));
    appearanceGrid->addWidget(m_colorSchemeCombo, 0, 1);
    appearanceGrid->addWidget(new QLabel(tr("Font size:"), appearanceGroup), 1, 0);
    m_fontScaleCombo = new QComboBox(appearanceGroup);
    for (const int percent : {80, 90, 100, 110, 125, 150, 175, 200})
        m_fontScaleCombo->addItem(tr("%1 %").arg(percent), percent);
    m_fontScaleCombo->setToolTip(tr("Text size of lists, menus and dialogs. Takes effect after a restart."));
    appearanceGrid->addWidget(m_fontScaleCombo, 1, 1);
    appearanceGrid->addWidget(new QLabel(tr("Speed graph background:"), appearanceGroup), 2, 0);
    m_speedGraphBgCombo = new QComboBox(appearanceGroup);
    m_speedGraphBgCombo->addItem(tr("Dark (eMule)"), 0);
    m_speedGraphBgCombo->addItem(tr("Light"), 1);
    m_speedGraphBgCombo->addItem(tr("Follow theme"), 2);
    m_speedGraphBgCombo->setToolTip(tr("Background of the speed graph in the toolbar."));
    appearanceGrid->addWidget(m_speedGraphBgCombo, 2, 1);
    appearanceGrid->addWidget(new QLabel(tr("Skin:"), appearanceGroup), 3, 0);
    auto* changeSkinBtn = new QPushButton(tr("Change Skin..."), appearanceGroup);
    changeSkinBtn->setToolTip(tr("Browse, install and apply skins."));
    appearanceGrid->addWidget(changeSkinBtn, 3, 1, Qt::AlignLeft);
    connect(changeSkinBtn, &QPushButton::clicked, this, &OptionsDialog::changeSkinRequested);
    appearanceGrid->setColumnStretch(2, 1);
    connect(m_colorSchemeCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    connect(m_fontScaleCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    connect(m_speedGraphBgCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    layout->addWidget(appearanceGroup);

    // --- Font group ---
    auto* fontGroup = new QGroupBox(tr("Font for Server-, Message- and IRC-Window"), page);
    auto* fontLayout = new QHBoxLayout(fontGroup);
    m_selectFontBtn = new QPushButton(tr("Select Font..."), fontGroup);
    fontLayout->addWidget(m_selectFontBtn);
    m_fontPreviewLabel = new QLabel(fontGroup);
    m_fontPreviewLabel->setStyleSheet(QStringLiteral("color: gray;"));
    fontLayout->addWidget(m_fontPreviewLabel);
    fontLayout->addStretch();
    connect(m_selectFontBtn, &QPushButton::clicked, this, [this] {
        QFont initial;
        if (!m_currentLogFont.isEmpty())
            initial.fromString(m_currentLogFont);
        bool ok = false;
        QFont font = QFontDialog::getFont(&ok, initial, this, tr("Select Font"));
        if (ok) {
            m_currentLogFont = font.toString();
            m_fontPreviewLabel->setText(QStringLiteral("%1, %2pt").arg(font.family()).arg(font.pointSize()));
            markDirty();
        }
    });
    layout->addWidget(fontGroup);

    // --- Auto completion group ---
    auto* autoCompGroup = new QGroupBox(tr("Auto completion (history function)"), page);
    auto* autoCompLayout = new QHBoxLayout(autoCompGroup);
    m_useAutoCompletionCheck = new QCheckBox(tr("Enabled"), autoCompGroup);
    autoCompLayout->addWidget(m_useAutoCompletionCheck);
    auto* resetBtn = new QPushButton(tr("Reset"), autoCompGroup);
    connect(resetBtn, &QPushButton::clicked, this, [resetBtn] {
        theUiState.setSearchHistory({});
        resetBtn->setEnabled(false);
    });
    autoCompLayout->addWidget(resetBtn);
    autoCompLayout->addStretch();
    layout->addWidget(autoCompGroup);

    layout->addStretch();
    return page;
}

// ---------------------------------------------------------------------------
// Connection page — matches MFC "Options Connection.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createConnectionPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    // === Row 1: Capacities | Limits ===
    auto* row1 = new QHBoxLayout;

    // --- Capacities group ---
    auto* capGroup = new QGroupBox(tr("Capacities"), page);
    auto* capLayout = new QGridLayout(capGroup);

    capLayout->addWidget(new QLabel(tr("Download"), capGroup), 0, 0);
    m_capacityDownloadSpin = new QSpinBox(capGroup);
    m_capacityDownloadSpin->setRange(1, 1000000);
    m_capacityDownloadSpin->setSuffix(tr(" KB/s"));
    m_capacityDownloadSpin->setKeyboardTracking(false);   // typing "125000" must not pass through 1: it cut the limit to 1
    capLayout->addWidget(m_capacityDownloadSpin, 0, 1);

    capLayout->addWidget(new QLabel(tr("Upload"), capGroup), 1, 0);
    m_capacityUploadSpin = new QSpinBox(capGroup);
    m_capacityUploadSpin->setRange(1, 1000000);
    m_capacityUploadSpin->setSuffix(tr(" KB/s"));
    m_capacityUploadSpin->setKeyboardTracking(false);
    capLayout->addWidget(m_capacityUploadSpin, 1, 1);

    row1->addWidget(capGroup);

    // --- Limits group ---
    auto* limGroup = new QGroupBox(tr("Limits"), page);
    auto* limLayout = new QGridLayout(limGroup);

    m_downloadLimitCheck = new QCheckBox(tr("Download limit"), limGroup);
    m_downloadLimitCheck->setToolTip(
        tr("For eD2K, ed3k and the networks ticked below, together. eD2K and ed3k are also held to a multiple of the "
           "upload: 3x below 4 KB/s, 4x up to 12 KB/s, 5x below 20 KB/s, 10x from there. "
           "Usenet, BitTorrent and hoster downloads are not."));
    limLayout->addWidget(m_downloadLimitCheck, 0, 0);
    m_downloadLimitLabel = new QLabel(QStringLiteral("0 KB/s"), limGroup);
    m_downloadLimitLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_downloadLimitLabel->setMinimumWidth(60);
    limLayout->addWidget(m_downloadLimitLabel, 0, 1);
    m_downloadLimitSlider = new QSlider(Qt::Horizontal, limGroup);
    m_downloadLimitSlider->setRange(1, 500);
    limLayout->addWidget(m_downloadLimitSlider, 1, 0, 1, 2);

    m_uploadLimitCheck = new QCheckBox(tr("Upload limit"), limGroup);
    limLayout->addWidget(m_uploadLimitCheck, 2, 0);
    m_uploadLimitLabel = new QLabel(QStringLiteral("0 KB/s"), limGroup);
    m_uploadLimitLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_uploadLimitLabel->setMinimumWidth(60);
    limLayout->addWidget(m_uploadLimitLabel, 2, 1);
    m_uploadLimitSlider = new QSlider(Qt::Horizontal, limGroup);
    m_uploadLimitSlider->setRange(1, 250);
    limLayout->addWidget(m_uploadLimitSlider, 3, 0, 1, 2);

    // Which networks the two limits hold besides eD2K + ed3k, as in the status bar pop-up
    limLayout->addWidget(new QLabel(tr("Also limit:"), limGroup), 4, 0, 1, 2);
    auto* limitNetworksRow = new QHBoxLayout;
    const auto addLimitNetwork = [&](const QString& text) {
        auto* box = new QCheckBox(text, limGroup);
        box->setChecked(true);
        box->setToolTip(tr("Off: these limits leave it out, only its own limits in the Options apply."));
        limitNetworksRow->addWidget(box);
        return box;
    };
    m_limitUsenetCheck = addLimitNetwork(tr("Usenet"));
    m_limitBtCheck = addLimitNetwork(tr("BitTorrent"));
    m_limitHosterCheck = addLimitNetwork(tr("Hoster"));
#ifndef EMULE_HAVE_BITTORRENT
    m_limitBtCheck->hide();
#endif
#ifndef EMULE_HAVE_HOSTER_JD
    m_limitHosterCheck->hide();
#endif
    limitNetworksRow->addStretch();
    limLayout->addLayout(limitNetworksRow, 5, 0, 1, 2);

    // Target rate per upload slot: unchecked = automatic
    m_slotRateCheck = new QCheckBox(tr("Target rate per upload slot"), limGroup);
    m_slotRateCheck->setToolTip(
        tr("A higher rate opens fewer upload slots: the upload limit divided by this "
           "rate, never fewer than two. Unchecked, the rate grows with the number of slots."));
    limLayout->addWidget(m_slotRateCheck, 6, 0);
    m_slotRateLabel = new QLabel(limGroup);
    m_slotRateLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_slotRateLabel->setMinimumWidth(60);
    limLayout->addWidget(m_slotRateLabel, 6, 1);
    m_slotRateSlider = new QSlider(Qt::Horizontal, limGroup);
    // KiB/s, the core's range
    m_slotRateSlider->setRange(static_cast<int>(Preferences::kMinUploadSlotTargetRate),
                              static_cast<int>(Preferences::kMaxUploadSlotTargetRateGui));
    m_slotRateSlider->setValue(20);
    m_slotRateSlider->setEnabled(false);
    limLayout->addWidget(m_slotRateSlider, 7, 0, 1, 2);
    // Own row: beside the checkbox it would widen the group past the page
    m_slotCountLabel = new QLabel(limGroup);
    m_slotCountLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_slotCountLabel->setEnabled(false);
    limLayout->addWidget(m_slotCountLabel, 8, 0, 1, 2);
    m_underfillSlotsCheck = new QCheckBox(tr("More slots while below the upload limit"), limGroup);
    m_underfillSlotsCheck->setToolTip(
        tr("When the upload limit is not reached because the peers take too little, "
           "open extra slots, up to twice the normal number."));
    limLayout->addWidget(m_underfillSlotsCheck, 9, 0, 1, 2);

    row1->addWidget(limGroup);
    layout->addLayout(row1);

    // === Row 2: Client Port group (full width) ===
    auto* portGroup = new QGroupBox(tr("Client Port"), page);
    auto* portLayout = new QGridLayout(portGroup);

    m_tcpPortLabel = new QLabel(tr("TCP"), portGroup);
    portLayout->addWidget(m_tcpPortLabel, 0, 0);
    m_tcpPortSpin = new QSpinBox(portGroup);
    m_tcpPortSpin->setRange(1, 65535);
    portLayout->addWidget(m_tcpPortSpin, 0, 1);

    m_udpPortLabel = new QLabel(tr("UDP"), portGroup);
    portLayout->addWidget(m_udpPortLabel, 1, 0);
    m_udpPortSpin = new QSpinBox(portGroup);
    m_udpPortSpin->setRange(1, 65535);
    portLayout->addWidget(m_udpPortSpin, 1, 1);

    auto* testPortsBtn = new QPushButton(tr("Test Ports"), portGroup);
    testPortsBtn->setToolTip(PortTest::NetworkTest::othersText());
    connect(testPortsBtn, &QPushButton::clicked, this, [this, testPortsBtn] { openPortTest(testPortsBtn); });
    portLayout->addWidget(testPortsBtn, 1, 3);

    auto* routerBtn = new QPushButton(tr("Open Router"), portGroup);
    routerBtn->setToolTip(tr("Opens the web page of this computer's router, where ports are forwarded"));
    connect(routerBtn, &QPushButton::clicked, this, [this] { openRouterPage(); });
    portLayout->addWidget(routerBtn, 0, 3);

    m_upnpCheck = new QCheckBox(tr("Use UPnP to Setup Ports"), portGroup);
    portLayout->addWidget(m_upnpCheck, 2, 0, 1, 2);

    // Advanced mode only: new ports at every start, from a range
    auto* randomRow = new QWidget(portGroup);
    auto* randomLayout = new QHBoxLayout(randomRow);
    randomLayout->setContentsMargins(0, 0, 0, 0);
    m_randomPortsCheck = new QCheckBox(tr("Randomize ports at startup, range"), randomRow);
    m_randomPortsCheck->setToolTip(
        tr("Picks new free ports from this range at every start: TCP, UDP unless it is "
           "disabled, and the BitTorrent port when BitTorrent is enabled. Use it with UPnP, "
           "or forward the whole range in your router."));
    randomLayout->addWidget(m_randomPortsCheck);
    m_randomPortMinSpin = new QSpinBox(randomRow);
    m_randomPortMinSpin->setRange(Preferences::kRandomPortFloor, 65535);
    m_randomPortMinSpin->setValue(50000);
    randomLayout->addWidget(m_randomPortMinSpin);
    randomLayout->addWidget(new QLabel(QStringLiteral("–"), randomRow));
    m_randomPortMaxSpin = new QSpinBox(randomRow);
    m_randomPortMaxSpin->setRange(Preferences::kRandomPortFloor, 65535);
    m_randomPortMaxSpin->setValue(60000);
    randomLayout->addWidget(m_randomPortMaxSpin);
    randomLayout->addStretch();
    const auto syncRandomRange = [this] {
        m_randomPortMinSpin->setEnabled(m_randomPortsCheck->isChecked());
        m_randomPortMaxSpin->setEnabled(m_randomPortsCheck->isChecked());
    };
    connect(m_randomPortsCheck, &QCheckBox::toggled, this, syncRandomRange);
    syncRandomRange();
    randomRow->setVisible(thePrefs.showExtControls());
    portLayout->addWidget(randomRow, 5, 0, 1, 4);
    if (auto* vpn = VpnPromo::label(VpnPromo::Pitch::HighId, portGroup))
        portLayout->addWidget(vpn, 6, 0, 1, 4);

    // Real forwarding status: GetNetworkInfo's portmap section on load, then the
    // daemon's pushes. Full sentence in the tooltip.
    m_portMapStatusLabel = new QLabel(tr("Port forwarding: unknown"), portGroup);
    m_portMapStatusLabel->setEnabled(false);
    portLayout->addWidget(m_portMapStatusLabel, 2, 2, 1, 2);
    if (m_ipc) {
        connect(m_ipc, &IpcClient::portMapStatusChanged, this, [this](const Ipc::IpcMessage& msg) {
            showPortMapStatus(msg.fieldMap(0));
        });
        // opened while the core was busy or reconnecting: the list never arrived (#67)
        connect(m_ipc, &IpcClient::connected, this, &OptionsDialog::requestNetworkInterfaces);
        connect(m_ipc, &IpcClient::connected, this, &OptionsDialog::loadMissingCoreValues);
    }

    // Bind selection: an interface of the daemon's host, or free text for an
    // address or a subnet. Filled from GetNetworkInterfaces.
    // No "IPv4 only" switch on purpose (#192): goal is max reachability by as many
    // peers as possible. A typed IPv4 literal still gives BindAddress::isIPv4Only().
    portLayout->addWidget(new QLabel(tr("Network interface"), portGroup), 3, 0);
    m_bindInterfaceCombo = new QComboBox(portGroup);
    m_bindInterfaceCombo->setEditable(true);
    m_bindInterfaceCombo->setInsertPolicy(QComboBox::NoInsert);
    m_bindInterfaceCombo->addItem(tr("Any"), QString());
    m_bindInterfaceCombo->setToolTip(
        tr("Use only this network interface, for example a VPN tunnel. Pick one from the "
           "list, or type an IP address or a subnet such as 10.64.0.0/10 (the interface "
           "holding an address in it). Connections through a proxy are not bound."));
    portLayout->addWidget(m_bindInterfaceCombo, 3, 1, 1, 3);
    m_bindHint = new QLabel(portGroup);
    m_bindHint->setWordWrap(true);
    portLayout->addWidget(m_bindHint, 4, 1, 1, 3);
    updateBindHint();

    layout->addWidget(portGroup);

    // === Row 3: Max. Sources/File | Connection Limits ===
    auto* row3 = new QHBoxLayout;

    auto* srcGroup = new QGroupBox(tr("Max. Sources/File"), page);
    auto* srcLayout = new QHBoxLayout(srcGroup);
    srcLayout->addWidget(new QLabel(tr("Hard limit"), srcGroup));
    m_maxSourcesSpin = new QSpinBox(srcGroup);
    m_maxSourcesSpin->setRange(1, 5000);
    m_maxSourcesSpin->setToolTip(tr("eD2K sources per file. ed3k has its own limit on the ed3k Connection page."));
    srcLayout->addWidget(m_maxSourcesSpin);
    row3->addWidget(srcGroup);

    auto* connGroup = new QGroupBox(tr("Connection Limits"), page);
    auto* connLayout = new QHBoxLayout(connGroup);
    connLayout->addWidget(new QLabel(tr("Max. connections"), connGroup));
    m_maxConnectionsSpin = new QSpinBox(connGroup);
    // The core keeps a uint16 and clamps only the low end (Preferences.cpp:3273-3275).
    // Stopping at 10 000 cut a larger stored limit down on the next OK.
    m_maxConnectionsSpin->setRange(1, 65535);
    m_maxConnectionsSpin->setToolTip(
        tr("eD2K connections only. BitTorrent, Usenet and ed3k have their own limits."));
    connLayout->addWidget(m_maxConnectionsSpin);
    row3->addWidget(connGroup);

    layout->addLayout(row3);

    // === Row 4: Checkboxes left | Network group right ===
    auto* row4 = new QHBoxLayout;

    auto* checkLayout = new QVBoxLayout;
    m_autoConnectCheck = new QCheckBox(tr("Autoconnect on startup"), page);
    checkLayout->addWidget(m_autoConnectCheck);
    m_reconnectCheck = new QCheckBox(tr("Reconnect on loss"), page);
    checkLayout->addWidget(m_reconnectCheck);
    m_overheadCheck = new QCheckBox(tr("Show overhead bandwidth"), page);
    checkLayout->addWidget(m_overheadCheck);
    auto* wizardBtn = new QPushButton(tr("Wizard..."), page);
    wizardBtn->setFixedWidth(100);
    connect(wizardBtn, &QPushButton::clicked, this, [this]() {
        // MFC opens its connection wizard here: straight to the speed page
        auto* wizard = new FirstStartWizard(m_ipc, this, FirstStartWizard::StartPage::Speed);
        wizard->setAttribute(Qt::WA_DeleteOnClose);
        connect(wizard, &QDialog::accepted, this,
                [this, wizard] { applyWizardResult(wizard->appliedSettings()); });
        wizard->setModal(true);   // not open(): a sheet on macOS
        wizard->show();
    });
    checkLayout->addWidget(wizardBtn);
    checkLayout->addStretch();
    row4->addLayout(checkLayout);

    auto* netGroup = new QGroupBox(tr("Network"), page);
    auto* netLayout = new QVBoxLayout(netGroup);
    m_kadEnabledCheck = new QCheckBox(tr("Kad"), netGroup);
    netLayout->addWidget(m_kadEnabledCheck);
    m_ed2kEnabledCheck = new QCheckBox(tr("eD2K"), netGroup);
    netLayout->addWidget(m_ed2kEnabledCheck);
    m_ipv6PrivacyAddressCheck = new QCheckBox(tr("Use IPv6 privacy address"), netGroup);
    m_ipv6PrivacyAddressCheck->setToolTip(
        tr("Connect to IPv6 peers and servers from the rotating temporary (RFC 4941) address. "
           "Off: always use the stable address, so peers can reach the address we advertise."));
    netLayout->addWidget(m_ipv6PrivacyAddressCheck);
    row4->addWidget(netGroup);

    layout->addLayout(row4);

    // Advanced mode only: connection checker (#115)
    auto* checkerRow = new QWidget(page);
    auto* checkerLayout = new QGridLayout(checkerRow);
    checkerLayout->setContentsMargins(0, 0, 0, 0);
    m_connCheckerCheck = new QCheckBox(tr("Pause networks while the internet connection is down"),
                                       checkerRow);
    m_connCheckerCheck->setToolTip(
        tr("Disconnects the eD2K server and pauses BitTorrent and Usenet while the internet is "
           "down, then reconnects when it is back. Kad keeps running and notices both. "
           "The optional address confirms Kad, and is the only check while Kad is off."));
    checkerLayout->addWidget(m_connCheckerCheck, 0, 0, 1, 2);
    checkerLayout->addWidget(new QLabel(tr("Check URL (optional)"), checkerRow), 1, 0);
    m_connCheckerUrlEdit = new QLineEdit(checkerRow);
    m_connCheckerUrlEdit->setPlaceholderText(QStringLiteral("https://example.com"));
    checkerLayout->addWidget(m_connCheckerUrlEdit, 1, 1);
    m_connCheckerHint = new QLabel(tr("Kad is off: set a URL, or the check does nothing."),
                                   checkerRow);
    m_connCheckerHint->setWordWrap(true);
    m_connCheckerHint->setStyleSheet(QStringLiteral("color: %1;").arg(roleColorName(TextRole::Caution)));
    checkerLayout->addWidget(m_connCheckerHint, 2, 0, 1, 2);
    const auto syncChecker = [this] {
        const bool on = m_connCheckerCheck->isChecked();
        m_connCheckerUrlEdit->setEnabled(on);
        m_connCheckerHint->setVisible(on && !m_kadEnabledCheck->isChecked()
                                      && m_connCheckerUrlEdit->text().trimmed().isEmpty());
    };
    connect(m_connCheckerCheck, &QCheckBox::toggled, this, syncChecker);
    connect(m_kadEnabledCheck, &QCheckBox::toggled, this, syncChecker);
    connect(m_connCheckerUrlEdit, &QLineEdit::textChanged, this, syncChecker);
    syncChecker();
    checkerRow->setVisible(thePrefs.showExtControls());
    layout->addWidget(checkerRow);

    layout->addStretch();

    // --- Wire slider ↔ label sync ---
    connect(m_downloadLimitSlider, &QSlider::valueChanged, this, [this](int val) {
        m_downloadLimitLabel->setText(limitText(val));
    });
    connect(m_uploadLimitSlider, &QSlider::valueChanged, this, [this](int val) {
        m_uploadLimitLabel->setText(limitText(val));
    });

    // --- Wire capacity spin → slider max ---
    connect(m_capacityDownloadSpin, &QSpinBox::valueChanged, this, [this](int val) {
        m_downloadLimitSlider->setMaximum(val);
    });
    connect(m_capacityUploadSpin, &QSpinBox::valueChanged, this, [this](int val) {
        m_uploadLimitSlider->setMaximum(val);
    });

    // --- Wire limit checkbox → slider enable/disable ---
    connect(m_downloadLimitCheck, &QCheckBox::toggled, this, [this](bool checked) {
        m_downloadLimitSlider->setEnabled(checked);
        m_downloadLimitLabel->setEnabled(checked);
    });
    connect(m_uploadLimitCheck, &QCheckBox::toggled, this, [this](bool checked) {
        m_uploadLimitSlider->setEnabled(checked);
        m_uploadLimitLabel->setEnabled(checked);
    });
    connect(m_slotRateCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_slotRateSlider->setEnabled(on);
        updateSlotRateLabel();
    });
    connect(m_slotRateSlider, &QSlider::valueChanged, this, [this] {
        updateSlotRateLabel();
        showDragSpeed(m_slotRateSlider, static_cast<int>(slotRateValue()));
    });
    // The slider max follows the line: limit, capacity when unlimited
    connect(m_uploadLimitSlider, &QSlider::valueChanged, this, &OptionsDialog::updateSlotRateRange);
    connect(m_uploadLimitCheck, &QCheckBox::toggled, this, &OptionsDialog::updateSlotRateRange);
    connect(m_capacityUploadSpin, &QSpinBox::valueChanged, this, &OptionsDialog::updateSlotRateRange);
    // The slot estimate follows the upload limit
    connect(m_uploadLimitSlider, &QSlider::valueChanged, this, &OptionsDialog::updateSlotRateLabel);
    connect(m_uploadLimitCheck, &QCheckBox::toggled, this, &OptionsDialog::updateSlotRateLabel);
    updateSlotRateLabel();

    // UL:DL ratio, live while sliding (MFC CPPgConnection::OnHScroll)
    connect(m_downloadLimitSlider, &QSlider::valueChanged, this, [this] {
        linkLimitSliders(true);
        showLimitTip(m_downloadLimitSlider);
    });
    connect(m_uploadLimitSlider, &QSlider::valueChanged, this, [this] {
        linkLimitSliders(false);
        showLimitTip(m_uploadLimitSlider);
    });
    for (QCheckBox* box : {m_downloadLimitCheck, m_uploadLimitCheck})
        connect(box, &QCheckBox::toggled, this, [this] { linkLimitSliders(false); });

    return page;
}

// ---------------------------------------------------------------------------
// Proxy page — matches MFC PPgProxy layout
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createProxyPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    // --- General group ---
    auto* generalGroup = new QGroupBox(tr("General"), page);
    auto* generalLayout = new QVBoxLayout(generalGroup);

    m_proxyEnableCheck = new QCheckBox(tr("Enable proxy"), generalGroup);
    generalLayout->addWidget(m_proxyEnableCheck);

    auto* generalForm = new QHBoxLayout;
    auto* labelCol = new QVBoxLayout;
    auto* editCol = new QVBoxLayout;

    labelCol->addWidget(new QLabel(tr("Proxy type:"), generalGroup));
    m_proxyTypeCombo = new QComboBox(generalGroup);
    m_proxyTypeCombo->addItem(tr("No Proxy"));    // 0
    m_proxyTypeCombo->addItem(tr("SOCKS4"));       // 1
    m_proxyTypeCombo->addItem(tr("SOCKS4a"));      // 2
    m_proxyTypeCombo->addItem(tr("SOCKS5"));       // 3
    m_proxyTypeCombo->addItem(tr("HTTP/1.0"));     // 4
    m_proxyTypeCombo->addItem(tr("HTTP/1.1"));     // 5
    editCol->addWidget(m_proxyTypeCombo);

    labelCol->addWidget(new QLabel(tr("Proxy host:"), generalGroup));
    m_proxyHostEdit = new QLineEdit(generalGroup);
    editCol->addWidget(m_proxyHostEdit);

    labelCol->addWidget(new QLabel(tr("Proxy port:"), generalGroup));
    m_proxyPortSpin = new QSpinBox(generalGroup);
    m_proxyPortSpin->setRange(1, 65535);
    m_proxyPortSpin->setValue(1080);
    editCol->addWidget(m_proxyPortSpin);

    generalForm->addLayout(labelCol);
    generalForm->addLayout(editCol, 1);
    generalLayout->addLayout(generalForm);

    m_proxyUsenetCheck = new QCheckBox(tr("Use for news servers"), generalGroup);
    m_proxyUsenetCheck->setToolTip(
        tr("Route Usenet downloads, availability checks and the news server Test "
           "button through this proxy too. News servers switch over as soon as you "
           "press OK.\n\n"
           "Every Usenet connection then passes through the proxy, so its speed caps "
           "the download, and many HTTP proxies only allow connections to port 443."));
    generalLayout->addWidget(m_proxyUsenetCheck);

    // names resolved behind the proxy: DoH through it
    auto* dohRow = new QHBoxLayout;
    m_proxyDohLabel = new QLabel(tr("DNS through proxy:"), generalGroup);
    dohRow->addWidget(m_proxyDohLabel);
    m_proxyDohCombo = new QComboBox(generalGroup);
    m_proxyDohCombo->setEditable(true);
    m_proxyDohCombo->setInsertPolicy(QComboBox::NoInsert);   // a typed URL is added on OK
    m_proxyDohCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_proxyDohCombo->setMinimumContentsLength(16);   // stretches; 24 pinned the dialog near 800 px
    m_proxyDohCombo->setToolTip(
        tr("Behind a proxy, host names (servers, sources, ed3k names, country flags) are "
           "looked up by DNS over HTTPS through the proxy, so they never reach your local "
           "DNS server.\n\n"
           "Pick a provider or type the URL of another one (RFC 8484), it is kept in the "
           "list. Off: names use your local DNS server, and hoster, tracker and news "
           "server flags are not shown.\n\n"
           "Works with SOCKS4a, SOCKS5 and HTTP proxies that allow HTTPS (CONNECT)."));
    m_proxyDohLabel->setBuddy(m_proxyDohCombo);
    dohRow->addWidget(m_proxyDohCombo, 1);
    m_proxyDohRemoveBtn = new QPushButton(tr("Remove"), generalGroup);
    m_proxyDohRemoveBtn->setToolTip(tr("Remove this URL from the list"));
    dohRow->addWidget(m_proxyDohRemoveBtn);
    generalLayout->addLayout(dohRow);
    fillProxyDohCombo(defaultDohUrl(), {});
    connect(m_proxyDohCombo, &QComboBox::currentTextChanged, this, &OptionsDialog::updateProxyDohRemoveButton);
    connect(m_proxyDohRemoveBtn, &QPushButton::clicked, this, [this] {
        const int i = m_proxyDohCombo->findText(m_proxyDohCombo->currentText().trimmed());
        if (i > 0 && m_proxyDohCombo->itemData(i, Qt::UserRole + 1).toBool())
            m_proxyDohCombo->removeItem(i);
        m_proxyDohCombo->setCurrentIndex(1);   // the default provider
        markDirty();
    });
    layout->addWidget(generalGroup);

    // --- Authentication group ---
    auto* authGroup = new QGroupBox(tr("Authentication"), page);
    auto* authLayout = new QVBoxLayout(authGroup);

    m_proxyAuthCheck = new QCheckBox(tr("Enable authentication"), authGroup);
    authLayout->addWidget(m_proxyAuthCheck);

    auto* authForm = new QHBoxLayout;
    auto* authLabelCol = new QVBoxLayout;
    auto* authEditCol = new QVBoxLayout;

    authLabelCol->addWidget(new QLabel(tr("Name:"), authGroup));
    m_proxyUserEdit = new QLineEdit(authGroup);
    authEditCol->addWidget(m_proxyUserEdit);

    authLabelCol->addWidget(new QLabel(tr("Password:"), authGroup));
    m_proxyPasswordEdit = new QLineEdit(authGroup);
    m_proxyPasswordEdit->setEchoMode(QLineEdit::Password);
    authEditCol->addWidget(m_proxyPasswordEdit);

    authForm->addLayout(authLabelCol);
    authForm->addLayout(authEditCol, 1);
    authLayout->addLayout(authForm);
    layout->addWidget(authGroup);

    layout->addStretch();

    // Set initial enabled states (all disabled until proxy is enabled)
    m_proxyTypeCombo->setEnabled(false);
    m_proxyHostEdit->setEnabled(false);
    m_proxyPortSpin->setEnabled(false);
    m_proxyAuthCheck->setEnabled(false);
    m_proxyUserEdit->setEnabled(false);
    m_proxyPasswordEdit->setEnabled(false);
    m_proxyUsenetCheck->setEnabled(false);
    m_proxyDohLabel->setEnabled(false);
    m_proxyDohCombo->setEnabled(false);
    m_proxyDohRemoveBtn->setEnabled(false);

    return page;
}

// ---------------------------------------------------------------------------
// Server page
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createServerPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    // --- Update group ---
    auto* updateGroup = new QGroupBox(tr("Update"), page);
    auto* updateLayout = new QVBoxLayout(updateGroup);

    // "Disable dead servers after [N] retries" (MFC: "Remove"; a dead server is disabled, #161)
    auto* retriesRow = new QHBoxLayout;
    auto* retriesLabel = new QLabel(tr("Disable dead servers after"), updateGroup);
    m_deadServerRetriesSpin = new QSpinBox(updateGroup);
    m_deadServerRetriesSpin->setRange(1, 99);
    m_deadServerRetriesSpin->setValue(20);
    auto* retriesSuffix = new QLabel(tr("retries"), updateGroup);
    retriesRow->addSpacing(20);
    retriesRow->addWidget(retriesLabel);
    retriesRow->addWidget(m_deadServerRetriesSpin);
    retriesRow->addWidget(retriesSuffix);
    retriesRow->addStretch();
    updateLayout->addLayout(retriesRow);

    // Remove the disabled ones; they stay out of the list for deadServerBlockDays (YAML)
    auto* removeDeadRow = new QHBoxLayout;
    m_removeDeadServersCheck = new QCheckBox(tr("Remove dead servers"), updateGroup);
    m_removeDeadServersCheck->setChecked(true);
    m_removeDeadServersCheck->setToolTip(
        tr("Remove a disabled server from the list. Server lists cannot add it back for a while (7 days by default); adding it by hand still works."));
    removeDeadRow->addSpacing(20);
    removeDeadRow->addWidget(m_removeDeadServersCheck);
    removeDeadRow->addStretch();
    updateLayout->addLayout(removeDeadRow);

    // "Auto-update server list at startup" + "List..." button
    auto* autoUpdateRow = new QHBoxLayout;
    m_autoUpdateServerListCheck = new QCheckBox(tr("Auto-update server list at startup"), updateGroup);
    m_listUrlBtn = new QPushButton(tr("List..."), updateGroup);
    autoUpdateRow->addWidget(m_autoUpdateServerListCheck);
    autoUpdateRow->addStretch();
    autoUpdateRow->addWidget(m_listUrlBtn);
    updateLayout->addLayout(autoUpdateRow);

    connect(m_listUrlBtn, &QPushButton::clicked, this, [this]() {
        TrackerListDialog dlg({tr("Server List URLs"),
                               tr("server.met downloads, tried in this order at startup until one "
                                  "works. One per line:"),
                               QStringLiteral("https://example.org/server.met"),
                               QStringLiteral("ServerListUrlsDialog"),
                               Preferences::defaultServerListURLs(),
                               tr("The server list URLs this version ships with"),
                               true},
                              menuIcon("Server.ico"), m_serverListURLs, this);
        if (dlg.exec() != QDialog::Accepted)
            return;
        // empty = back to the shipped defaults
        QStringList list = dlg.trackers();
        if (list.isEmpty())
            list = Preferences::defaultServerListURLs();
        if (list != m_serverListURLs) {
            m_serverListURLs = list;
            markDirty();
        }
    });

    // "Update server list when connecting to a server"
    m_addServersFromServerCheck = new QCheckBox(tr("Update server list when connecting to a server"), updateGroup);
    updateLayout->addWidget(m_addServersFromServerCheck);

    // "Update server list when a client connects"
    m_addServersFromClientsCheck = new QCheckBox(tr("Update server list when a client connects"), updateGroup);
    updateLayout->addWidget(m_addServersFromClientsCheck);

    layout->addWidget(updateGroup);

    // --- Miscellaneous group ---
    auto* miscGroup = new QGroupBox(tr("Miscellaneous"), page);
    auto* miscLayout = new QVBoxLayout(miscGroup);

    // "Use smart LowID check on connect"
    m_smartLowIdCheck = new QCheckBox(tr("Use smart LowID check on connect"), miscGroup);
    miscLayout->addWidget(m_smartLowIdCheck);

    m_serverPreferIPv6Check = new QCheckBox(tr("Prefer IPv6 when IPv4 gives a Low ID"), miscGroup);
    m_serverPreferIPv6Check->setToolTip(
        tr("Reconnect to a server over its IPv6 address when the IPv4 connection got a Low ID"));
    miscLayout->addWidget(m_serverPreferIPv6Check);

    // #156: port opened after start
    m_reachabilityWatchCheck = new QCheckBox(tr("Recheck a Low ID when the port opens later"), miscGroup);
    m_reachabilityWatchCheck->setToolTip(
        tr("While Low ID or Kad firewalled: recheck after 2, 10, 30 and 60 minutes and when a peer "
           "reaches us, then get a High ID without disconnecting"));
    miscLayout->addWidget(m_reachabilityWatchCheck);

    // "Safe Connect"
    m_safeServerConnectCheck = new QCheckBox(tr("Safe Connect"), miscGroup);
    miscLayout->addWidget(m_safeServerConnectCheck);

    // LowID<->LowID rendezvous (not in MFC)
    m_natTraversalCheck = new QCheckBox(tr("Connect Low ID to Low ID through server or Kad buddy (NAT traversal)"), miscGroup);
    m_natTraversalCheck->setToolTip(
        tr("Lets two Low ID clients find each other's address through a server that supports it "
           "or a Kad buddy, then connect over IPv6 or QUIC"));
    miscLayout->addWidget(m_natTraversalCheck);

    m_natDialUnlistedCheck = new QCheckBox(tr("Always use a source's server for NAT callback"), miscGroup);
    m_natDialUnlistedCheck->setToolTip(
        tr("Also asks a source's server that is not in your server list. "
           "It is pinged once first and is not added to the list"));
    auto* natDialRow = new QHBoxLayout;
    natDialRow->setContentsMargins(20, 0, 0, 0);
    natDialRow->addWidget(m_natDialUnlistedCheck);
    miscLayout->addLayout(natDialRow);

    // "Autoconnect to servers in static list only"
    m_autoConnectStaticOnlyCheck = new QCheckBox(tr("Autoconnect to servers in static list only"), miscGroup);
    miscLayout->addWidget(m_autoConnectStaticOnlyCheck);

    // "Use priority system"
    m_useServerPrioritiesCheck = new QCheckBox(tr("Use priority system"), miscGroup);
    miscLayout->addWidget(m_useServerPrioritiesCheck);

    // "Use the manual (user-sorted) server order" — enables Move Up/Down in the
    // server list and tries servers in that order at auto-connect (#24).
    m_useUserSortedServerListCheck = new QCheckBox(tr("Use the manual server order (drag/Move Up-Down)"), miscGroup);
    miscLayout->addWidget(m_useUserSortedServerListCheck);

    // "Set manually added servers to high priority"
    m_manualHighPrioCheck = new QCheckBox(tr("Set manually added servers to high priority"), miscGroup);
    miscLayout->addWidget(m_manualHighPrioCheck);

    // Global search stops asking servers after N files (0 = ask all)
    auto* maxFilesRow = new QHBoxLayout;
    auto* maxFilesLabel = new QLabel(tr("Stop global search after"), miscGroup);
    m_globalSearchMaxFilesSpin = new QSpinBox(miscGroup);
    m_globalSearchMaxFilesSpin->setRange(0, static_cast<int>(Preferences::kGlobalSearchMaxFilesLimit));
    m_globalSearchMaxFilesSpin->setSingleStep(100);
    m_globalSearchMaxFilesSpin->setValue(2000);
    m_globalSearchMaxFilesSpin->setSpecialValueText(tr("no limit"));
    m_globalSearchMaxFilesSpin->setToolTip(
        tr("A global search asks one server after another and stops once this many files were found. 0 asks every server."));
    maxFilesRow->addWidget(maxFilesLabel);
    maxFilesRow->addWidget(m_globalSearchMaxFilesSpin);
    maxFilesRow->addWidget(new QLabel(tr("results"), miscGroup));
    maxFilesRow->addStretch();
    miscLayout->addLayout(maxFilesRow);

    layout->addWidget(miscGroup);

    layout->addStretch();
    return page;
}

// ---------------------------------------------------------------------------
// Shared-folder tree helpers
// ---------------------------------------------------------------------------

namespace {

/// Check box toggles of the shared-folder tree; with Ctrl held (Cmd or Ctrl on macOS)
/// the whole subtree follows, as MFC OnLButtonDown / OnKeyDown (DirectoryTreeCtrl.cpp:136)
class SharedDirsDelegate : public QStyledItemDelegate {
public:
    using Subtree = std::function<void(const QModelIndex& index, bool checked)>;

    SharedDirsDelegate(Subtree subtree, QObject* parent)
        : QStyledItemDelegate(parent), m_subtree(std::move(subtree)) {}

    bool editorEvent(QEvent* event, QAbstractItemModel* model,
                     const QStyleOptionViewItem& option, const QModelIndex& index) override
    {
        const bool recurse = isToggleEvent(event)
            && (static_cast<QInputEvent*>(event)->modifiers()
                & (Qt::ControlModifier | Qt::MetaModifier));
        const QVariant before = index.data(Qt::CheckStateRole);
        if (!QStyledItemDelegate::editorEvent(event, model, option, index))
            return false;
        const QVariant after = index.data(Qt::CheckStateRole);
        if (recurse && after != before)   // the walk runs on a worker
            m_subtree(index, after.toInt() == Qt::Checked);
        return true;
    }

private:
    [[nodiscard]] static bool isToggleEvent(const QEvent* event)
    {
        switch (event->type()) {
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::MouseButtonDblClick:
        case QEvent::KeyPress:
            return true;
        default:
            return false;
        }
    }

    Subtree m_subtree;
};

} // anonymous namespace

// ---------------------------------------------------------------------------
// Directories page — matches MFC "Options Directories.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createDirectoriesPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    // --- Incoming Files group ---
    auto* incomingGroup = new QGroupBox(tr("Incoming Files"), page);
    auto* incomingBox = new QVBoxLayout(incomingGroup);
    auto* incomingLayout = new QHBoxLayout;
    incomingBox->addLayout(incomingLayout);
    // Editable like MFC IDC_INCFILES: typed or pasted paths are checked on Apply
    m_incomingDirEdit = new QLineEdit(incomingGroup);
    incomingLayout->addWidget(m_incomingDirEdit);
    auto* incomingBrowseBtn = new QPushButton(incomingGroup);
    incomingBrowseBtn->setIcon(style()->standardIcon(QStyle::SP_DirOpenIcon));
    incomingBrowseBtn->setFixedSize(28, 28);
    incomingLayout->addWidget(incomingBrowseBtn);
    incomingBox->addWidget(addFolderStatus(m_incomingDirEdit));
    layout->addWidget(incomingGroup);

    connect(incomingBrowseBtn, &QPushButton::clicked, this, [this] {
        const QString dir = FolderPickerDialog::getExistingDirectory(
            this, m_ipc, QStringLiteral("incomingDir"), tr("Select Incoming Directory"),
            m_incomingDirEdit->text());
        if (!dir.isEmpty())
            m_incomingDirEdit->setText(dir);
    });

    // --- Temporary Files group ---
    auto* tempGroup = new QGroupBox(tr("Temporary Files"), page);
    auto* tempLayout = new QHBoxLayout(tempGroup);
    // several folders: one row each (MFC: one field, "|" between them)
    m_tempDirRows = new QVBoxLayout;
    m_tempDirRows->setContentsMargins(0, 0, 0, 0);
    m_tempDirRows->setSpacing(4);
    tempLayout->addLayout(m_tempDirRows, 1);
    addTempDirRow({});
    // MFC IDC_SELTEMPDIRADD, shown with ext controls only
    auto* tempAddBtn = new QPushButton(tr("Add"), tempGroup);
    tempAddBtn->setToolTip(tr("Add another temporary folder"));
    tempAddBtn->setVisible(thePrefs.showExtControls());
    tempLayout->addWidget(tempAddBtn, 0, Qt::AlignTop);
    tempGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);   // rows stay together; the tree takes the height
    layout->addWidget(tempGroup);
    connect(tempAddBtn, &QPushButton::clicked, this, [this] {
        const QStringList dirs = tempDirsFromEdit();
        const QString dir = FolderPickerDialog::getExistingDirectory(
            this, m_ipc, QStringLiteral("tempDir"), tr("Add Temporary Directory"), dirs.value(0));
        if (dir.isEmpty() || dirs.contains(dir))
            return;
        // an empty row takes it, else a new one
        const auto empty = std::ranges::find_if(m_tempDirEdits, [](const QLineEdit* e) { return e->text().trimmed().isEmpty(); });
        (empty != m_tempDirEdits.end() ? *empty : addTempDirRow({}))->setText(dir);
        markDirty();
    });

    // --- Shared Directories group ---
    // macOS: Ctrl+click is the right click there, it opens the menu
#ifdef Q_OS_MACOS
    const QString sharedTitle = tr("Shared Directories (Cmd+Click includes subdirectories)");
#else
    const QString sharedTitle = tr("Shared Directories (Ctrl+Click includes subdirectories)");
#endif
    auto* sharedGroup = new QGroupBox(sharedTitle, page);
    auto* sharedLayout = new QVBoxLayout(sharedGroup);

    m_sharedDirsTree = new QTreeView(sharedGroup);
    m_sharedDirsTree->setHeaderHidden(true);
    // the core's disk, read on a worker (or over IPC when on another host): a sleeping
    // disk never holds the dialog. Windows: takes UNC shares as added roots (MFC).
    m_folderTreeModel = new FolderTreeModel(m_ipc, true, this);
    m_sharedDirsTree->setModel(m_folderTreeModel);
    m_sharedDirsTree->setItemDelegate(new SharedDirsDelegate(
        [this](const QModelIndex& idx, bool checked) {
            m_folderTreeModel->setSubtreeChecked(idx, checked, unshareableDirs());
        },
        m_sharedDirsTree));
    connect(m_folderTreeModel, &FolderTreeModel::homeKnown, this, [this](const QString& home) {
        m_folderTreeModel->reveal(home);
    });
    connect(m_folderTreeModel, &FolderTreeModel::revealed, this, [this](const QModelIndex& idx) {
        m_sharedDirsTree->scrollTo(idx, QAbstractItemView::PositionAtTop);   // expands the folders above
        m_sharedDirsTree->expand(idx);
    });
    connect(m_folderTreeModel, &FolderTreeModel::checksChanged, this, &OptionsDialog::markDirty);
    connect(m_folderTreeModel, &FolderTreeModel::loading, new TreeLoadSpinner(m_sharedDirsTree),
            &TreeLoadSpinner::setLoading);
    connect(m_folderTreeModel, &FolderTreeModel::treeCut, this, [this](const QString& path) {
        QMessageBox::information(this, tr("Shared Directories"),
            tr("\"%1\" holds more than %2 folders. Only the first %2 were selected.")
                .arg(QDir::toNativeSeparators(path), QLocale().toString(kFolderTreeCap)));
    });
    m_sharedDirsTree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_sharedDirsTree, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        showSharedDirsMenu(m_sharedDirsTree->indexAt(pos), m_sharedDirsTree->viewport()->mapToGlobal(pos));
    });

    giveListRoom(m_sharedDirsTree, 8);
    sharedLayout->addWidget(m_sharedDirsTree);
    // a folder that is gone has no row in the tree
    m_sharedDirsStatus = new QLabel(sharedGroup);
    m_sharedDirsStatus->setWordWrap(true);
    m_sharedDirsStatus->setStyleSheet(QStringLiteral("color: %1;").arg(roleColorName(TextRole::Error)));
    m_sharedDirsStatus->hide();
    sharedLayout->addWidget(m_sharedDirsStatus);
    layout->addWidget(sharedGroup, 1);  // stretch factor for the tree

    // --- Add UNC share button: a core on Windows (MFC IDC_UNCADD) ---
    auto* uncBtn = new QPushButton(tr("Add UNC share"), page);
    uncBtn->setVisible(m_folderTreeModel->windowsRoots());
    connect(m_folderTreeModel, &FolderTreeModel::rootsLoaded, uncBtn,
            [this, uncBtn] { uncBtn->setVisible(m_folderTreeModel->windowsRoots()); });
    connect(uncBtn, &QPushButton::clicked, this, [this]() {
        const QString path = FolderLister::askUncShare(this);
        if (path.isEmpty())
            return;
        if (!SharedDirState::isSharedDir(sharedDirsChecked(), path)) {
            if (!thePrefs.isShareableDirectory(path))
                return;
            m_folderTreeModel->checkPath(path);
            for (const QString& root : uncShareRoots({path}))
                m_folderTreeModel->addRoot(root, uncLabel(root));
            markDirty();   // checkPath() emits no dataChanged
        }
        m_folderTreeModel->reveal(path);
    });
    layout->addWidget(uncBtn, 0, Qt::AlignLeft);

    // typed paths settle first; then every 30 s while the page shows
    m_folderStatusTimer = new QTimer(this);
    m_folderStatusTimer->setSingleShot(true);
    connect(m_folderStatusTimer, &QTimer::timeout, this, &OptionsDialog::updateFolderStatus);
    connect(m_folderTreeModel, &FolderTreeModel::checksChanged, this, [this] { m_folderStatusTimer->start(500); });

    return page;
}

// ---------------------------------------------------------------------------
// Files page — matches MFC "Options Files.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createFilesPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    // === Initializations group ===
    auto* initGroup = new QGroupBox(tr("Initializations"), page);
    auto* initLayout = new QVBoxLayout(initGroup);

    m_addFilesPausedCheck = new QCheckBox(tr("Add files to download in paused mode"), initGroup);
    initLayout->addWidget(m_addFilesPausedCheck);

    m_autoSharedFilesPrioCheck = new QCheckBox(tr("Add new shared files with auto priority"), initGroup);
    initLayout->addWidget(m_autoSharedFilesPrioCheck);

    m_autoDownloadPrioCheck = new QCheckBox(tr("Add new downloads with auto priority"), initGroup);
    initLayout->addWidget(m_autoDownloadPrioCheck);

    m_saveLoadSourcesCheck = new QCheckBox(tr("Remember download sources between restarts"),
                                           initGroup);
    m_saveLoadSourcesCheck->setToolTip(
        tr("Stores each download's best sources in the temp folder and reconnects to them on "
           "the next start, so a rare file does not have to find its peers again."));
    initLayout->addWidget(m_saveLoadSourcesCheck);

    auto* cleanupRow = new QHBoxLayout;
    m_autoCleanupFilenamesCheck = new QCheckBox(tr("Auto cleanup file names of new downloads"), initGroup);
    cleanupRow->addWidget(m_autoCleanupFilenamesCheck);
    cleanupRow->addStretch();
    auto* editCleanupBtn = new QPushButton(tr("Edit..."), initGroup);
    connect(editCleanupBtn, &QPushButton::clicked, this, &OptionsDialog::editFilenameCleanups);
    cleanupRow->addWidget(editCleanupBtn);
    initLayout->addLayout(cleanupRow);

    layout->addWidget(initGroup);

    // === Miscellaneous group ===
    auto* miscGroup = new QGroupBox(tr("Miscellaneous"), page);
    auto* miscLayout = new QVBoxLayout(miscGroup);

    m_transferFullChunksCheck = new QCheckBox(tr("Try to transfer full chunks to all uploads"), miscGroup);
    miscLayout->addWidget(m_transferFullChunksCheck);

    m_previewPrioCheck = new QCheckBox(tr("Try to download preview chunks first"), miscGroup);
    m_previewPrioCheck->setToolTip(
        tr("First and last part of videos and archives first, from eD2K and ed3k sources, "
           "web sources and in torrents."));
    miscLayout->addWidget(m_previewPrioCheck);

    m_downloadSeekingCheck = new QCheckBox(tr("Enable seeking in downloads"), miscGroup);
    m_downloadSeekingCheck->setToolTip(
        tr("Preview of an unfinished download (eD2K, ed3k, web sources): when the player "
           "seeks, the parts there are downloaded first and the player waits for them. Off: the file "
           "is played as it is on disk. BitTorrent, Usenet and hoster previews always fetch what the player reads."));
    m_downloadSeekingCheck->setVisible(thePrefs.showExtControls());
    miscLayout->addWidget(m_downloadSeekingCheck);

    m_watchClipboardCheck = new QCheckBox(tr("Watch clipboard for eD2K, ed3k and magnet links"), miscGroup);
    miscLayout->addWidget(m_watchClipboardCheck);

    // no MFC original: MFC only logs + status bar (IsFileExisting, LOG_STATUSBAR)
    m_knownLinkPopupCheck = new QCheckBox(tr("Show a message for links already downloading or shared"), miscGroup);
    m_knownLinkPopupCheck->setToolTip(
        tr("Off: a clicked link for a file you already download or share is only noted in the "
           "log and the status bar."));
    miscLayout->addWidget(m_knownLinkPopupCheck);

    m_advancedCalcRemainingCheck = new QCheckBox(tr("Use advanced calculation method for remaining time"), miscGroup);
    miscLayout->addWidget(m_advancedCalcRemainingCheck);

    m_startNextPausedCheck = new QCheckBox(tr("Start next paused file when a file completes"), miscGroup);
    miscLayout->addWidget(m_startNextPausedCheck);

    // Indented sub-checkboxes for same-category preferences
    auto* sameCatLayout = new QVBoxLayout;
    sameCatLayout->setContentsMargins(30, 0, 0, 0);
    m_preferSameCatCheck = new QCheckBox(tr("Prefer same category"), miscGroup);
    m_preferSameCatCheck->setEnabled(false);
    sameCatLayout->addWidget(m_preferSameCatCheck);
    m_onlySameCatCheck = new QCheckBox(tr("Only in same category"), miscGroup);
    m_onlySameCatCheck->setEnabled(false);
    sameCatLayout->addWidget(m_onlySameCatCheck);
    miscLayout->addLayout(sameCatLayout);

    // Wire start-next-paused toggle → enable/disable sub-checkboxes
    connect(m_startNextPausedCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_preferSameCatCheck->setEnabled(on);
        m_onlySameCatCheck->setEnabled(on);
    });

    m_rememberDownloadedCheck = new QCheckBox(tr("Remember downloaded files"), miscGroup);
    miscLayout->addWidget(m_rememberDownloadedCheck);

    m_rememberCancelledCheck = new QCheckBox(tr("Remember cancelled files"), miscGroup);
    miscLayout->addWidget(m_rememberCancelledCheck);
    // Advanced mode only
    m_autoRenameMajorityCheck = new QCheckBox(tr("Rename downloads to the name most sources use"), miscGroup);
    m_autoRenameMajorityCheck->setToolTip(
        tr("Renames a download once when at least 5 sources and 60% of them use the same name. "
           "Never after you renamed it yourself, and not when the file looks fake."));
    m_autoRenameMajorityCheck->setVisible(thePrefs.showExtControls());
    miscLayout->addWidget(m_autoRenameMajorityCheck);
    // Advanced mode only
    m_watchSharedDirsCheck = new QCheckBox(tr("Watch shared folders for new files"), miscGroup);
    m_watchSharedDirsCheck->setToolTip(
        tr("Shares files added to a shared folder as they appear. When off, new files are "
           "only picked up on restart or when you reload the shared files."));
    m_watchSharedDirsCheck->setVisible(thePrefs.showExtControls());
    miscLayout->addWidget(m_watchSharedDirsCheck);
    // Advanced mode only
    {
        auto* pollRowWidget = new QWidget(miscGroup);
        auto* pollRow = new QHBoxLayout(pollRowWidget);
        pollRow->setContentsMargins(20, 0, 0, 0);
        pollRow->addWidget(new QLabel(tr("Check network shares every:"), pollRowWidget));
        m_sharedDirsPollSpin = new QSpinBox(pollRowWidget);
        m_sharedDirsPollSpin->setRange(0, Preferences::kSharedDirsPollMinutesMax);
        m_sharedDirsPollSpin->setSuffix(tr(" min"));
        m_sharedDirsPollSpin->setSpecialValueText(tr("never"));
        m_sharedDirsPollSpin->setToolTip(
            tr("Shared folders on a NAS or other network share cannot be watched, so they are "
               "checked at this interval. Only a folder whose contents changed is rescanned.\n\n"
               "0 = never: new files there show up only after a reload or restart."));
        pollRow->addWidget(m_sharedDirsPollSpin);
        pollRow->addStretch();
        pollRowWidget->setVisible(thePrefs.showExtControls());
        miscLayout->addWidget(pollRowWidget);
        connect(m_watchSharedDirsCheck, &QCheckBox::toggled, m_sharedDirsPollSpin, &QWidget::setEnabled);
    }

    m_seenFileIndexCheck = new QCheckBox(tr("Remember files seen in search results"), miscGroup);
    m_seenFileIndexCheck->setToolTip(
        tr("Keeps a local record of the files that turned up in your searches and the "
           "names they went by, so later searches can show what you have seen before."));
    miscLayout->addWidget(m_seenFileIndexCheck);

    // Advanced mode only
    {
        auto* skipRowWidget = new QWidget(miscGroup);
        auto* skipRow = new QHBoxLayout(skipRowWidget);
        skipRow->setContentsMargins(0, 0, 0, 0);
        skipRow->addWidget(new QLabel(tr("Never share files or folders:"), skipRowWidget));
        m_skippedShareExtsEdit = new QLineEdit(skipRowWidget);
        m_skippedShareExtsEdit->setPlaceholderText(QStringLiteral(".dctmp .crdownload @eaDir/"));
        m_skippedShareExtsEdit->setToolTip(
            tr("Files in shared and incoming folders whose names end in one of these are neither "
               "hashed nor shared, e.g. downloads other programs have not finished yet "
               "(\".crdownload\") or names without an extension (\"SYNOINDEX_MEDIA_INFO\"). "
               "An entry ending in / is a folder name: that folder and everything in it are "
               "never shared, e.g. NAS thumbnail and recycle folders (\"@eaDir/\", \"#recycle/\"). "
               "Separate them with spaces or commas."));
        skipRow->addWidget(m_skippedShareExtsEdit, 1);
        auto* resetBtn = new QPushButton(tr("Default"), skipRowWidget);
        connect(resetBtn, &QPushButton::clicked, this, [this] {
            m_skippedShareExtsEdit->setText(Preferences::defaultSkippedShareExtensions().join(u' '));
        });
        skipRow->addWidget(resetBtn);
        skipRowWidget->setVisible(thePrefs.showExtControls());
        miscLayout->addWidget(skipRowWidget);
    }

    auto* rehashRow = new QHBoxLayout;
    rehashRow->addStretch();
    m_rehashAllBtn = new QPushButton(tr("Rehash All Files..."), miscGroup);
    m_rehashAllBtn->setToolTip(
        tr("Reads every shared file again and rebuilds known.met from the result. "
           "Only needed after hard disk errors."));
    m_rehashAllBtn->setEnabled(m_ipc != nullptr);
    connect(m_rehashAllBtn, &QPushButton::clicked, this, &OptionsDialog::rehashAllSharedFiles);
    rehashRow->addWidget(m_rehashAllBtn);
    miscLayout->addLayout(rehashRow);

    layout->addWidget(miscGroup);

    // === Archives group: every network that unpacks (Usenet, hosters) ===
    auto* archiveGroup = new QGroupBox(tr("Archives"), page);
    auto* archiveLayout = new QVBoxLayout(archiveGroup);
    archiveLayout->addWidget(new QLabel(tr("Passwords to try (one per line)"), archiveGroup));
    m_archivePasswordsEdit = new QPlainTextEdit(archiveGroup);
    m_archivePasswordsEdit->setTabChangesFocus(true);
    m_archivePasswordsEdit->setFixedHeight(m_archivePasswordsEdit->fontMetrics().lineSpacing() * 4 + 12);
    m_archivePasswordsEdit->setToolTip(
        tr("Tried in turn on a password-protected archive after the download's own "
           "password, for Usenet and hoster downloads. The first one that opens it "
           "is used.\n\nRAR and 7z need 7-Zip or unrar installed; ZIP does not."));
    archiveLayout->addWidget(m_archivePasswordsEdit);
    m_archiveRecursiveCheck = new QCheckBox(tr("Unpack archives found inside archives"), archiveGroup);
    m_archiveRecursiveCheck->setToolTip(
        tr("A ZIP or RAR that comes out of an archive is unpacked as well, up to "
           "three levels deep. The inner archive is removed afterwards when "
           "archives are deleted after unpacking."));
    archiveLayout->addWidget(m_archiveRecursiveCheck);
    layout->addWidget(archiveGroup);

    // === Video Player group ===
    auto* videoGroup = new QGroupBox(tr("Video Player"), page);
    auto* videoLayout = new QVBoxLayout(videoGroup);

    videoLayout->addWidget(new QLabel(tr("Command"), videoGroup));
    auto* cmdRow = new QHBoxLayout;
    m_videoPlayerCmdEdit = new QLineEdit(videoGroup);
    cmdRow->addWidget(m_videoPlayerCmdEdit);
    auto* browseVideoBtn = new QPushButton(videoGroup);
    browseVideoBtn->setIcon(style()->standardIcon(QStyle::SP_DirOpenIcon));
    browseVideoBtn->setFixedSize(28, 28);
    cmdRow->addWidget(browseVideoBtn);
    videoLayout->addLayout(cmdRow);

    connect(browseVideoBtn, &QPushButton::clicked, this, [this] {
        QString file = FileDialogs::openFile(
            this, QStringLiteral("videoPlayer"), tr("Select Video Player"), {}, m_videoPlayerCmdEdit->text());
        if (!file.isEmpty())
            m_videoPlayerCmdEdit->setText(file);
    });

    videoLayout->addWidget(new QLabel(tr("Arguments"), videoGroup));
    m_videoPlayerArgsEdit = new QLineEdit(videoGroup);
    videoLayout->addWidget(m_videoPlayerArgsEdit);

    m_previewSkipsGapsCheck = new QCheckBox(tr("Skip missing parts while no source is sending"), videoGroup);
    m_previewSkipsGapsCheck->setToolTip(
        tr("Preview of an unfinished eD2K or ed3k download with \"Enable seeking in downloads\" on: "
           "when no source has sent for 3 seconds, the player runs on through parts not downloaded "
           "yet, without a proper picture there. Off: it waits for them, and many players then hang "
           "and ignore further seeks."));
    videoLayout->addWidget(m_previewSkipsGapsCheck);

    layout->addWidget(videoGroup);

    layout->addStretch();
    return page;
}

// ---------------------------------------------------------------------------
// Notifications page — matches MFC "Options Notifications.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createNotificationsPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    // === Pop-up Message group ===
    auto* popupGroup = new QGroupBox(tr("Pop-up Message"), page);
    auto* popupLayout = new QVBoxLayout(popupGroup);

    m_soundGroup = new QButtonGroup(this);

    // "No sound" row with "Test" button right-aligned
    auto* noSoundRow = new QHBoxLayout;
    m_noSoundRadio = new QRadioButton(tr("No sound"), popupGroup);
    noSoundRow->addWidget(m_noSoundRadio);
    noSoundRow->addStretch();
    m_testSoundBtn = new QPushButton(tr("Test"), popupGroup);
    m_testSoundBtn->setFixedWidth(80);
    noSoundRow->addWidget(m_testSoundBtn);
    popupLayout->addLayout(noSoundRow);

    // "Play sound" radio
    m_playSoundRadio = new QRadioButton(tr("Play sound"), popupGroup);
    popupLayout->addWidget(m_playSoundRadio);

    // Indented sound file row
    auto* soundFileRow = new QHBoxLayout;
    soundFileRow->setContentsMargins(30, 0, 0, 0);
    m_soundFileEdit = new QLineEdit(popupGroup);
    soundFileRow->addWidget(m_soundFileEdit);
    m_soundBrowseBtn = new QPushButton(popupGroup);
    m_soundBrowseBtn->setIcon(style()->standardIcon(QStyle::SP_DirOpenIcon));
    m_soundBrowseBtn->setFixedSize(28, 28);
    soundFileRow->addWidget(m_soundBrowseBtn);
    popupLayout->addLayout(soundFileRow);

    // "Speak notification message" radio (disabled — no QTextToSpeech)
    m_speakRadio = new QRadioButton(tr("Speak notification message"), popupGroup);
    m_speakRadio->setEnabled(false);
    popupLayout->addWidget(m_speakRadio);

    m_soundGroup->addButton(m_noSoundRadio, 0);
    m_soundGroup->addButton(m_playSoundRadio, 1);
    m_soundGroup->addButton(m_speakRadio, 2);
    m_noSoundRadio->setChecked(true);

    layout->addWidget(popupGroup);

    // Wire sound radio → enable/disable file controls
    auto updateSoundControls = [this]() {
        bool playSoundOn = m_playSoundRadio->isChecked();
        m_soundFileEdit->setEnabled(playSoundOn);
        m_soundBrowseBtn->setEnabled(playSoundOn);
    };
    connect(m_noSoundRadio, &QRadioButton::toggled, this, updateSoundControls);
    connect(m_playSoundRadio, &QRadioButton::toggled, this, updateSoundControls);
    updateSoundControls();

    // Browse for sound file
    connect(m_soundBrowseBtn, &QPushButton::clicked, this, [this]() {
        QString file = FileDialogs::openFile(
            this, QStringLiteral("notifySound"), tr("Select Sound File"),
            tr("Sound Files (*.wav *.mp3 *.ogg);;All Files (*)"), m_soundFileEdit->text());
        if (!file.isEmpty())
            m_soundFileEdit->setText(file);
    });

    // Test button — the pop-up, with the sound this page selects right now
    // (MFC PPgNotify.cpp:236-256). MFC also mails it; not here — deliberate, 2026-10.
    connect(m_testSoundBtn, &QPushButton::clicked, this, [this]() {
        emit testNotificationRequested(m_playSoundRadio->isChecked() ? m_soundFileEdit->text()
                                                                     : QString());
    });

    // === Pop-up when group ===
    auto* whenGroup = new QGroupBox(tr("Pop-up when"), page);
    auto* whenLayout = new QVBoxLayout(whenGroup);

    m_notifyLogCheck = new QCheckBox(tr("Log entry added"), whenGroup);
    whenLayout->addWidget(m_notifyLogCheck);

    // MFC "Chat session started" + "Chat message received": in the Messages group below

    m_notifyDownloadAddedCheck = new QCheckBox(tr("Download added"), whenGroup);
    whenLayout->addWidget(m_notifyDownloadAddedCheck);

    m_notifyDownloadFinishedCheck = new QCheckBox(tr("Download finished (*)"), whenGroup);
    whenLayout->addWidget(m_notifyDownloadFinishedCheck);

    // Indented: not in MFC, which always opened the file on a click (issue #149)
    auto* openFinishedLayout = new QVBoxLayout;
    openFinishedLayout->setContentsMargins(30, 0, 0, 0);
    m_notifyOpenFinishedCheck = new QCheckBox(tr("Open the file when the pop-up is clicked"), whenGroup);
    m_notifyOpenFinishedCheck->setToolTip(
        tr("Only when the core runs on this computer. Otherwise a click shows the Transfers window."));
    m_notifyOpenFinishedCheck->setEnabled(false);
    openFinishedLayout->addWidget(m_notifyOpenFinishedCheck);
    whenLayout->addLayout(openFinishedLayout);

    // MFC says "New eMule version detected"; this fires on a new version of *this*
    // app (VersionChecker's newVersionAvailable), so the name has to match it.
    m_notifyNewVersionCheck = new QCheckBox(tr("New eMule Qt version detected"), whenGroup);
    whenLayout->addWidget(m_notifyNewVersionCheck);

    m_notifyUrgentCheck = new QCheckBox(tr("Urgent: out of disk space, server connection lost (*)"), whenGroup);
    whenLayout->addWidget(m_notifyUrgentCheck);

    layout->addWidget(whenGroup);

    // === Messages group: every chat notice in one place (friends, IRC, ed3k rooms) ===
    auto* chatGroup = new QGroupBox(tr("Messages (friends, IRC, ed3k rooms)"), page);
    auto* chatLayout = new QVBoxLayout(chatGroup);
    m_notifyChatCheck = new QCheckBox(tr("Pop-up when a chat session starts"), chatGroup);
    chatLayout->addWidget(m_notifyChatCheck);
    // indented: MFC "Chat message received"
    auto* chatMsgLayout = new QVBoxLayout;
    chatMsgLayout->setContentsMargins(30, 0, 0, 0);
    m_notifyChatMsgCheck = new QCheckBox(tr("Pop-up on every chat message"), chatGroup);
    m_notifyChatMsgCheck->setEnabled(false);
    chatMsgLayout->addWidget(m_notifyChatMsgCheck);
    chatLayout->addLayout(chatMsgLayout);
    m_chatUnreadBadgeCheck = new QCheckBox(tr("Mark unread messages on the toolbar and the status bar"), chatGroup);
    m_chatUnreadBadgeCheck->setToolTip(tr("A red \"!\" on the Messages and IRC buttons, a blinking icon in the status bar"));
    chatLayout->addWidget(m_chatUnreadBadgeCheck);
    m_chatSoundCheck = new QCheckBox(tr("Play a sound on new messages"), chatGroup);
    m_chatSoundCheck->setToolTip(tr("The sound file above, else the system sound"));
    chatLayout->addWidget(m_chatSoundCheck);
    auto* alertRow = new QHBoxLayout;
    alertRow->addWidget(new QLabel(tr("Draw attention to the window:"), chatGroup));
    m_chatAlertCombo = new QComboBox(chatGroup);
    m_chatAlertCombo->addItem(tr("Never"), int(Preferences::ChatAlertNever));
    m_chatAlertCombo->addItem(tr("On private messages and my nick"), int(Preferences::ChatAlertMention));
    m_chatAlertCombo->addItem(tr("On every message"), int(Preferences::ChatAlertAll));
    m_chatAlertCombo->setToolTip(tr("Flashes the taskbar button or bounces the dock icon while the window is in the background"));
    alertRow->addWidget(m_chatAlertCombo);
    alertRow->addStretch();
    chatLayout->addLayout(alertRow);
    layout->addWidget(chatGroup);

    connect(m_notifyDownloadFinishedCheck, &QCheckBox::toggled,
            m_notifyOpenFinishedCheck, &QCheckBox::setEnabled);

    // Wire Chat started → Chat message received enable
    connect(m_notifyChatCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_notifyChatMsgCheck->setEnabled(on);
        if (!on) m_notifyChatMsgCheck->setChecked(false);
    });

    // === (*) Email Notifications group ===
    auto* emailGroup = new QGroupBox(tr("(*) Email Notifications"), page);
    auto* emailLayout = new QVBoxLayout(emailGroup);

    m_emailEnabledCheck = new QCheckBox(tr("Enable email notifications"), emailGroup);
    emailLayout->addWidget(m_emailEnabledCheck);

    // SMTP server button (centered)
    auto* smtpRow = new QHBoxLayout;
    smtpRow->addStretch();
    m_smtpServerBtn = new QPushButton(tr("SMTP server..."), emailGroup);
    m_smtpServerBtn->setEnabled(false);
    smtpRow->addWidget(m_smtpServerBtn);
    smtpRow->addStretch();
    emailLayout->addLayout(smtpRow);

    // Recipient address row
    auto* recipientRow = new QHBoxLayout;
    auto* recipientLabel = new QLabel(tr("Recipient address:"), emailGroup);
    recipientLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    recipientLabel->setMinimumWidth(120);
    recipientRow->addWidget(recipientLabel);
    m_emailRecipientEdit = new QLineEdit(emailGroup);
    m_emailRecipientEdit->setEnabled(false);
    recipientRow->addWidget(m_emailRecipientEdit);
    emailLayout->addLayout(recipientRow);

    // Sender address row
    auto* senderRow = new QHBoxLayout;
    auto* senderLabel = new QLabel(tr("Sender address:"), emailGroup);
    senderLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    senderLabel->setMinimumWidth(120);
    senderRow->addWidget(senderLabel);
    m_emailSenderEdit = new QLineEdit(emailGroup);
    m_emailSenderEdit->setEnabled(false);
    senderRow->addWidget(m_emailSenderEdit);
    emailLayout->addLayout(senderRow);

    layout->addWidget(emailGroup);

    // Wire email enabled → SMTP/recipient/sender
    connect(m_emailEnabledCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_smtpServerBtn->setEnabled(on);
        m_emailRecipientEdit->setEnabled(on);
        m_emailSenderEdit->setEnabled(on);
    });

    // SMTP server dialog
    connect(m_smtpServerBtn, &QPushButton::clicked, this, [this]() {
        FitDialog dlg(this);
        dlg.setWindowTitle(tr("SMTP Server Settings"));
        // MFC IDD_SMTPSERVER (emule.rc:464-482): a Connection and an Authentication group.
        auto* outer = new QVBoxLayout(&dlg);
        auto* connGroup = new QGroupBox(tr("Connection"), &dlg);
        auto* form = new QFormLayout(connGroup);
        outer->addWidget(connGroup);

        auto* serverEdit = new QLineEdit(m_smtpServer, &dlg);
        form->addRow(tr("Server:"), serverEdit);

        auto* portSpin = new QSpinBox(&dlg);
        portSpin->setRange(1, 65535);
        portSpin->setValue(m_smtpPort);
        form->addRow(tr("Port:"), portSpin);

        auto* securityCombo = new QComboBox(&dlg);
        securityCombo->setObjectName(QStringLiteral("smtpSecurity"));
        securityCombo->addItems({tr("None"), QStringLiteral("SSL/TLS"), QStringLiteral("STARTTLS")});
        securityCombo->setCurrentIndex(m_smtpSecurity);
        form->addRow(tr("Security:"), securityCombo);
        // Choosing a mode sets its usual port, as MFC (SMTPdialog.cpp:98-116).
        connect(securityCombo, &QComboBox::activated, portSpin, [portSpin](int index) {
            portSpin->setValue(SmtpClient::defaultPort(static_cast<SmtpSecurity>(index)));
        });

        auto* authGroup = new QGroupBox(tr("Authentication"), &dlg);
        auto* authForm = new QFormLayout(authGroup);
        outer->addWidget(authGroup);

        auto* authCombo = new QComboBox(&dlg);
        authCombo->setObjectName(QStringLiteral("smtpAuth"));
        authCombo->addItems({tr("None"), QStringLiteral("PLAIN"), QStringLiteral("LOGIN")});
        authCombo->setCurrentIndex(m_smtpAuth);
        authForm->addRow(tr("Authentication method:"), authCombo);

        auto* userEdit = new QLineEdit(m_smtpUser, &dlg);
        authForm->addRow(tr("Username:"), userEdit);

        auto* passEdit = new QLineEdit(m_smtpPassword, &dlg);
        passEdit->setEchoMode(QLineEdit::Password);
        authForm->addRow(tr("Password:"), passEdit);

        auto* btnLayout = new QHBoxLayout;
        auto* okBtn = new QPushButton(tr("OK"), &dlg);
        auto* cancelBtn = new QPushButton(tr("Cancel"), &dlg);
        btnLayout->addStretch();
        auto* okCancel = new QDialogButtonBox(&dlg);
        okCancel->addButton(okBtn, QDialogButtonBox::AcceptRole);
        okCancel->addButton(cancelBtn, QDialogButtonBox::RejectRole);
        btnLayout->addWidget(okCancel);
        outer->addLayout(btnLayout);

        connect(okBtn, &QPushButton::clicked, &dlg, &QDialog::accept);
        connect(cancelBtn, &QPushButton::clicked, &dlg, &QDialog::reject);

        if (dlg.exec() == QDialog::Accepted) {
            m_smtpServer = serverEdit->text();
            m_smtpPort = portSpin->value();
            m_smtpAuth = authCombo->currentIndex();
            m_smtpSecurity = securityCombo->currentIndex();
            m_smtpUser = userEdit->text();
            m_smtpPassword = passEdit->text();
            markDirty();
        }
    });

    layout->addStretch();
    return page;
}

namespace {

/// One line of the IRC page's option tree. A group has no accessors.
struct IrcTreeOption {
    const char* key;      ///< the preference's IPC key; a made-up one for a group
    const char* parent;   ///< key of the group it sits under, or nullptr
    const char* text;
    bool (Preferences::*get)() const;
    void (Preferences::*set)(bool);
};

/// MFC CPPgIRC's tree (PPgIRC.cpp:92-115), in its order.
constexpr IrcTreeOption kIrcTreeOptions[] = {
    {"ircConnectHelpChannel", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Connect to help channel"),
     &Preferences::ircConnectHelpChannel, &Preferences::setIrcConnectHelpChannel},
    {"ircLoadChannelList", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Load server channel list on connect"),
     &Preferences::ircLoadChannelList, &Preferences::setIrcLoadChannelList},
    {"ircAddTimestamp", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Add timestamp to messages"),
     &Preferences::ircAddTimestamp, &Preferences::setIrcAddTimestamp},
    {"#ignoreInfo", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore info messages"), nullptr, nullptr},
    {"ircIgnoreMiscInfoMessages", "#ignoreInfo", QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore misc. info messages"),
     &Preferences::ircIgnoreMiscInfoMessages, &Preferences::setIrcIgnoreMiscInfoMessages},
    {"ircIgnoreJoinMessages", "#ignoreInfo", QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore Join info messages"),
     &Preferences::ircIgnoreJoinMessages, &Preferences::setIrcIgnoreJoinMessages},
    {"ircIgnorePartMessages", "#ignoreInfo", QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore Part info messages"),
     &Preferences::ircIgnorePartMessages, &Preferences::setIrcIgnorePartMessages},
    {"ircIgnoreQuitMessages", "#ignoreInfo", QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore Quit info messages"),
     &Preferences::ircIgnoreQuitMessages, &Preferences::setIrcIgnoreQuitMessages},
    {"ircIgnorePingPong", "#ignoreInfo", QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore Ping? Pong! messages"),
     &Preferences::ircIgnorePingPong, &Preferences::setIrcIgnorePingPong},
    {"#ignoreProto", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore eMule protocol messages"), nullptr, nullptr},
    {"ircIgnoreEmuleAddFriendMsgs", "#ignoreProto",
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore eMule add friend protocol messages"),
     &Preferences::ircIgnoreEmuleAddFriendMsgs, &Preferences::setIrcIgnoreEmuleAddFriendMsgs},
    {"ircIgnoreEmuleSendLinkMsgs", "#ignoreProto",
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Ignore eMule send link protocol messages"),
     &Preferences::ircIgnoreEmuleSendLinkMsgs, &Preferences::setIrcIgnoreEmuleSendLinkMsgs},
    {"ircAllowEmuleAddFriend", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Allow others to add you as a friend"),
     &Preferences::ircAllowEmuleAddFriend, &Preferences::setIrcAllowEmuleAddFriend},
    {"ircAcceptLinks", nullptr,
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Accept eD2K links in IRC (Use only with caution!)"),
     &Preferences::ircAcceptLinks, &Preferences::setIrcAcceptLinks},
    {"ircAcceptLinksFriendsOnly", "ircAcceptLinks", QT_TRANSLATE_NOOP("eMule::OptionsDialog", "From friends only"),
     &Preferences::ircAcceptLinksFriendsOnly, &Preferences::setIrcAcceptLinksFriendsOnly},
    {"ircShowSmileys", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Show smileys"),
     &Preferences::ircShowSmileys, &Preferences::setIrcShowSmileys},
    {"ircPlaySoundEvents", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Play sound events"),
     &Preferences::ircPlaySoundEvents, &Preferences::setIrcPlaySoundEvents},
    {"ircEnableUTF8", nullptr, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Enable UTF-8"),
     &Preferences::ircEnableUTF8, &Preferences::setIrcEnableUTF8},
};

} // namespace

QTreeWidgetItem* OptionsDialog::ircTreeItem(const char* key) const
{
    const QString wanted = QString::fromLatin1(key);
    QList<QTreeWidgetItem*> pending{m_ircMiscTree->invisibleRootItem()};
    while (!pending.isEmpty()) {
        QTreeWidgetItem* item = pending.takeLast();
        if (item->data(0, Qt::UserRole).toString() == wanted)
            return item;
        for (int i = 0; i < item->childCount(); ++i)
            pending.append(item->child(i));
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// IRC page — matches MFC "Options IRC.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createIRCPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    // --- Server group ---
    auto* serverGroup = new QGroupBox(tr("Server"), page);
    auto* serverLayout = new QVBoxLayout(serverGroup);
    m_ircServerEdit = new QLineEdit(serverGroup);
    m_ircServerEdit->setPlaceholderText(QStringLiteral("irc.mindforge.org:6667"));
    serverLayout->addWidget(m_ircServerEdit);
    layout->addWidget(serverGroup);

    // --- Nick group ---
    auto* nickGroup = new QGroupBox(tr("Nick"), page);
    auto* nickLayout = new QVBoxLayout(nickGroup);
    m_ircNickEdit = new QLineEdit(nickGroup);
    m_ircNickEdit->setMaxLength(25);
    nickLayout->addWidget(m_ircNickEdit);
    layout->addWidget(nickGroup);

    // --- Channels group ---
    auto* channelsGroup = new QGroupBox(tr("Channels"), page);
    auto* channelsLayout = new QVBoxLayout(channelsGroup);
    m_ircUseChannelFilterCheck = new QCheckBox(tr("Use channel list filter"), channelsGroup);
    channelsLayout->addWidget(m_ircUseChannelFilterCheck);

    auto* filterRow = new QHBoxLayout;
    auto* nameLabel = new QLabel(tr("Name"), channelsGroup);
    m_ircChannelFilterNameEdit = new QLineEdit(channelsGroup);
    auto* usersLabel = new QLabel(tr("Users"), channelsGroup);
    m_ircChannelFilterUsersSpin = new QSpinBox(channelsGroup);
    m_ircChannelFilterUsersSpin->setRange(0, 99999);
    m_ircChannelFilterUsersSpin->setValue(0);
    filterRow->addWidget(nameLabel);
    filterRow->addWidget(m_ircChannelFilterNameEdit, 1);
    filterRow->addWidget(usersLabel);
    filterRow->addWidget(m_ircChannelFilterUsersSpin);
    channelsLayout->addLayout(filterRow);

    m_ircChannelFilterNameEdit->setEnabled(false);
    m_ircChannelFilterUsersSpin->setEnabled(false);
    connect(m_ircUseChannelFilterCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_ircChannelFilterNameEdit->setEnabled(on);
        m_ircChannelFilterUsersSpin->setEnabled(on);
    });
    layout->addWidget(channelsGroup);

    // --- Perform group ---
    auto* performGroup = new QGroupBox(tr("Perform"), page);
    auto* performLayout = new QVBoxLayout(performGroup);
    m_ircUsePerformCheck = new QCheckBox(tr("Use perform string on connect"), performGroup);
    performLayout->addWidget(m_ircUsePerformCheck);
    m_ircPerformEdit = new QLineEdit(performGroup);
    m_ircPerformEdit->setEnabled(false);
    performLayout->addWidget(m_ircPerformEdit);
    connect(m_ircUsePerformCheck, &QCheckBox::toggled, m_ircPerformEdit, &QLineEdit::setEnabled);
    layout->addWidget(performGroup);

    // --- Miscellaneous group ---
    auto* miscGroup = new QGroupBox(tr("Miscellaneous"), page);
    auto* miscLayout = new QVBoxLayout(miscGroup);
    // Not a ListTreeWidget: single column with a hidden header, so there is no
    // column layout to persist.
    m_ircMiscTree = new QTreeWidget(miscGroup);
    m_ircMiscTree->setHeaderHidden(true);
    m_ircMiscTree->setProperty(kOptionsSearchItems, true);
    m_ircMiscTree->setRootIsDecorated(true);
    m_ircMiscTree->setIndentation(20);

    for (const IrcTreeOption& opt : kIrcTreeOptions) {
        QTreeWidgetItem* parent = opt.parent ? ircTreeItem(opt.parent) : m_ircMiscTree->invisibleRootItem();
        auto* item = new QTreeWidgetItem(parent);
        item->setText(0, tr(opt.text));
        item->setData(0, Qt::UserRole, QString::fromLatin1(opt.key));
        if (opt.get) {
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(0, Qt::Unchecked);
        } else {
            // a group follows its children
            item->setFlags(item->flags() | Qt::ItemIsAutoTristate | Qt::ItemIsUserCheckable);
        }
    }

    m_ircMiscTree->expandAll();
    giveListRoom(m_ircMiscTree, 8);
    miscLayout->addWidget(m_ircMiscTree);
    layout->addWidget(miscGroup);

    layout->addStretch();

    // --- markDirty connections ---
    connect(m_ircServerEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_ircNickEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_ircUseChannelFilterCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ircChannelFilterNameEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_ircChannelFilterUsersSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_ircUsePerformCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_ircPerformEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_ircMiscTree, &QTreeWidget::itemChanged, this, [this] { markDirty(); });

    return page;
}

// ---------------------------------------------------------------------------
// Messages and Comments page — matches MFC "Options Messages and Comments.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createMessagesPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    // --- Messages group ---
    auto* msgGroup = new QGroupBox(tr("Messages"), page);
    auto* msgLayout = new QVBoxLayout(msgGroup);

    msgLayout->addWidget(new QLabel(tr("Filter messages containing: (Separator | )"), msgGroup));
    m_messageFilterEdit = new QLineEdit(msgGroup);
    msgLayout->addWidget(m_messageFilterEdit);

    m_msgFriendsOnlyCheck = new QCheckBox(tr("Accept from friends only"), msgGroup);
    msgLayout->addWidget(m_msgFriendsOnlyCheck);

    m_advancedSpamFilterCheck = new QCheckBox(tr("Advanced spam filter"), msgGroup);
    msgLayout->addWidget(m_advancedSpamFilterCheck);

    // Indented captcha checkbox
    auto* captchaLayout = new QHBoxLayout;
    captchaLayout->setContentsMargins(20, 0, 0, 0);
    m_requireCaptchaCheck = new QCheckBox(tr("Require captcha authentication"), msgGroup);
    captchaLayout->addWidget(m_requireCaptchaCheck);
    captchaLayout->addStretch();
    msgLayout->addLayout(captchaLayout);

    m_showSmileysCheck = new QCheckBox(tr("Show smileys"), msgGroup);
    msgLayout->addWidget(m_showSmileysCheck);

    layout->addWidget(msgGroup);

    // --- Chats group: friends, IRC and ed3k rooms (notices: Notifications page) ---
    auto* chatGroup = new QGroupBox(tr("Chats (friends, IRC, ed3k rooms)"), page);
    auto* chatLayout = new QVBoxLayout(chatGroup);
    m_chatWebLinksCheck = new QCheckBox(tr("Make web links (http, https) clickable in chats"), chatGroup);
    m_chatWebLinksCheck->setToolTip(tr("Off: only ed2k, ed3k and magnet links can be clicked. Opening a web link tells its owner your IP address"));
    chatLayout->addWidget(m_chatWebLinksCheck);
    m_chatModStarCheck = new QCheckBox(tr("Mark ed3k room moderators by a star instead of \"@\""), chatGroup);
    chatLayout->addWidget(m_chatModStarCheck);
    // room.md §6: off = a file line, a click fetches
    m_chatRoomMediaCheck = new QCheckBox(tr("Show images in ed3k rooms"), chatGroup);
    m_chatRoomMediaCheck->setToolTip(tr("Images come from your room neighbours only. Off: the file name shows, a click downloads it"));
    chatLayout->addWidget(m_chatRoomMediaCheck);
    m_chatRoomVideosCheck = new QCheckBox(tr("Auto download videos (played muted)"), chatGroup);
    {
        auto* row = new QHBoxLayout;
        row->setContentsMargins(20, 0, 0, 0);
        row->addWidget(m_chatRoomVideosCheck);
        chatLayout->addLayout(row);
    }
    connect(m_chatRoomMediaCheck, &QCheckBox::toggled, m_chatRoomVideosCheck, &QWidget::setEnabled);
    // room.md §2.7: told in our presences, so members see "Start private chat" for us
    m_chatRoomPrivateCheck = new QCheckBox(tr("Allow room members to send me private messages (ed3k)"), chatGroup);
    m_chatRoomPrivateCheck->setToolTip(tr("Members of your ed3k rooms can invite you to a private chat. You are asked each time. "
                                          "In a chat you accept, the other member learns your node and IP address, unless you hide"));
    chatLayout->addWidget(m_chatRoomPrivateCheck);
    layout->addWidget(chatGroup);

    // --- Comments group ---
    auto* cmtGroup = new QGroupBox(tr("Comments"), page);
    auto* cmtLayout = new QVBoxLayout(cmtGroup);

    cmtLayout->addWidget(new QLabel(tr("Ignore comments containing: (Separator | )"), cmtGroup));
    m_commentFilterEdit = new QLineEdit(cmtGroup);
    cmtLayout->addWidget(m_commentFilterEdit);

    m_indicateRatingsCheck = new QCheckBox(tr("Indicate downloads with comments/rating by icon"), cmtGroup);
    cmtLayout->addWidget(m_indicateRatingsCheck);

    layout->addWidget(cmtGroup);
    layout->addStretch();

    // Wire captcha enabled state to spam filter checkbox
    connect(m_advancedSpamFilterCheck, &QCheckBox::toggled,
            m_requireCaptchaCheck, &QCheckBox::setEnabled);

    return page;
}

// ---------------------------------------------------------------------------
// Security page — matches MFC "Options Security.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createSecurityPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(4, 4, 4, 4);

    // --- IP Filter group ---
    auto* ipFilterGroup = new QGroupBox(tr("IP Filter"), page);
    auto* ipFilterLayout = new QVBoxLayout(ipFilterGroup);

    // MFC had no switch: an empty list was the only way off
    auto* enableRow = new QHBoxLayout;
    m_ipFilterEnabledCheck = new QCheckBox(tr("Enable"), ipFilterGroup);
    m_ipFilterEnabledCheck->setChecked(true);
    m_ipFilterEnabledCheck->setToolTip(tr("Off: ipfilter.dat is not loaded"));
    enableRow->addWidget(m_ipFilterEnabledCheck);
    m_filterServersByIPCheck = new QCheckBox(tr("Filter servers too"), ipFilterGroup);
    enableRow->addWidget(m_filterServersByIPCheck);
    enableRow->addStretch();
    ipFilterLayout->addLayout(enableRow);

    // Filter level row: label "Filter level:  <", spin (0-255), Reload button, Edit button
    auto* filterLevelRow = new QHBoxLayout;
    filterLevelRow->addSpacing(20);
    filterLevelRow->addWidget(new QLabel(tr("Filter level:   <"), ipFilterGroup));
    m_ipFilterLevelSpin = new QSpinBox(ipFilterGroup);
    m_ipFilterLevelSpin->setRange(0, 255);
    m_ipFilterLevelSpin->setValue(127);
    filterLevelRow->addWidget(m_ipFilterLevelSpin);
    filterLevelRow->addSpacing(10);
    m_reloadIPFilterBtn = new QPushButton(tr("Reload"), ipFilterGroup);
    filterLevelRow->addWidget(m_reloadIPFilterBtn);
    auto* editBtn = new QPushButton(tr("Edit..."), ipFilterGroup);
    connect(editBtn, &QPushButton::clicked, this, [this]() {
        // own editor: the OS may hand .dat to a media player; the core's file over IPC
        TextFileEditDialog::editConfig(m_ipc, Ipc::ConfigFileName::IpFilter,
            QDir(thePrefs.configDir()).filePath(QStringLiteral("ipfilter.dat")), tr("Edit IP Filter"), this,
            [self = QPointer<OptionsDialog>(this)](const QString&) {
                if (self && self->m_reloadIPFilterBtn->isEnabled())
                    self->m_reloadIPFilterBtn->click();
            });
    });
    filterLevelRow->addWidget(editBtn);
    filterLevelRow->addStretch();
    ipFilterLayout->addLayout(filterLevelRow);
    connect(m_ipFilterEnabledCheck, &QCheckBox::toggled, m_filterServersByIPCheck, &QWidget::setEnabled);
    connect(m_ipFilterEnabledCheck, &QCheckBox::toggled, m_ipFilterLevelSpin, &QWidget::setEnabled);
    connect(m_ipFilterEnabledCheck, &QCheckBox::toggled, m_reloadIPFilterBtn, &QWidget::setEnabled);

    // Update from URL row
    ipFilterLayout->addWidget(new QLabel(
        tr("Update from URL: (filter.dat- or PeerGuardian-format, .gz/.zip accepted)"),
        ipFilterGroup));
    auto* urlRow = new QHBoxLayout;
    m_ipFilterUpdateUrlEdit = new QLineEdit(ipFilterGroup);
    m_ipFilterUpdateUrlEdit->setPlaceholderText(QString(Preferences::kDefaultIpFilterUpdateUrl));
    urlRow->addWidget(m_ipFilterUpdateUrlEdit);
    auto* loadBtn = new QPushButton(tr("Load"), ipFilterGroup);
    connect(loadBtn, &QPushButton::clicked, this, [this, loadBtn]() {
        const QString url = urlPrefFieldValue(m_ipFilterUpdateUrlEdit,
                                              Preferences::kDefaultIpFilterUpdateUrl);
        loadBtn->setEnabled(false);
        loadBtn->setText(tr("Loading..."));

        // The daemon owns ipfilter.dat: let it download, save and reload the list
        if (m_ipc && m_ipc->isConnected()) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::UpdateIpFilterNow);
            req.append(url);
            m_ipc->sendRequest(std::move(req),
                [loadBtn, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
                    if (!self)
                        return;
                    loadBtn->setEnabled(true);
                    loadBtn->setText(tr("Load"));
                    if (!resp.isValid() || resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0)) {
                        AsyncMessageBox::warning(self, tr("IP Filter"),
                            tr("Failed to download IP filter: %1").arg(tr("the core did not answer")));
                        return;
                    }
                    const QCborArray out = resp.field(1).toArray();
                    if (!out.at(0).toBool()) {
                        AsyncMessageBox::warning(self, tr("IP Filter"),
                            tr("Failed to download IP filter: %1").arg(out.at(2).toString()));
                        return;
                    }
                    AsyncMessageBox::information(self, tr("IP Filter"),
                        tr("IP filter updated and reloaded (%n range(s)).", nullptr,
                           static_cast<int>(out.at(1).toInteger())));
                });
            return;
        }

        eMule::HttpFileDownload::fetch(this, QUrl(url), eMule::IpFilterUpdater::downloadOptions(),
            [this, loadBtn](const eMule::HttpFileDownload::Result& r) {
                loadBtn->setEnabled(true);
                loadBtn->setText(tr("Load"));

                const QByteArray& data = r.data;
                const QString& entryName = r.entryName;
                if (!r.ok) {
                    QMessageBox::warning(this, tr("IP Filter"),
                        tr("Failed to download IP filter: %1").arg(r.error));
                    return;
                }
                if (data.isEmpty()) {
                    QMessageBox::warning(this, tr("IP Filter"),
                        tr("Downloaded IP filter is empty."));
                    return;
                }

                const QString path = QDir(thePrefs.configDir())
                                         .filePath(QStringLiteral("ipfilter.dat"));
                QFile f(path);
                if (!f.open(QIODevice::WriteOnly)) {
                    QMessageBox::warning(this, tr("IP Filter"),
                        tr("Failed to save IP filter: %1").arg(f.errorString()));
                    return;
                }
                f.write(data);
                f.close();

                if (m_ipc && m_ipc->isConnected()) {
                    Ipc::IpcMessage msg(Ipc::IpcMsgType::ReloadIPFilter);
                    m_ipc->sendRequest(std::move(msg));
                }
                QMessageBox::information(this, tr("IP Filter"),
                    entryName.isEmpty()
                        ? tr("IP filter updated and reloaded.")
                        : tr("IP filter updated and reloaded (unpacked \"%1\").").arg(entryName));
            });
    });
    urlRow->addWidget(loadBtn);
    ipFilterLayout->addLayout(urlRow);

    // Scheduled download, done by the core
    auto* autoRow = new QHBoxLayout;
    m_ipFilterAutoUpdateCheck = new QCheckBox(tr("Update automatically every"), ipFilterGroup);
    autoRow->addWidget(m_ipFilterAutoUpdateCheck);
    m_ipFilterUpdateDaysSpin = new QSpinBox(ipFilterGroup);
    m_ipFilterUpdateDaysSpin->setRange(1, 365);
    m_ipFilterUpdateDaysSpin->setValue(1);
    m_ipFilterUpdateDaysSpin->setSuffix(tr(" days"));
    m_ipFilterUpdateDaysSpin->setEnabled(false);
    autoRow->addWidget(m_ipFilterUpdateDaysSpin);
    autoRow->addStretch();
    ipFilterLayout->addLayout(autoRow);
    connect(m_ipFilterAutoUpdateCheck, &QCheckBox::toggled, m_ipFilterUpdateDaysSpin, &QWidget::setEnabled);

    layout->addWidget(ipFilterGroup);

    // --- See My Shared Files/Directories group ---
    auto* sharedGroup = new QGroupBox(tr("See My Shared Files/Directories"), page);
    auto* sharedLayout = new QGridLayout(sharedGroup);
    // one row per network (MFC has eD2K's alone); ids are the pref's values
    const auto accessRow = [this, sharedGroup, sharedLayout](int row, const QString& network) {
        auto* group = new QButtonGroup(this);
        sharedLayout->addWidget(new QLabel(network, sharedGroup), row, 0);
        const std::pair<QString, int> choices[] = {{tr("Everybody"), 2}, {tr("Friends only"), 1}, {tr("Nobody"), 0}};
        int column = 1;
        for (const auto& [text, id] : choices) {
            auto* radio = new QRadioButton(text, sharedGroup);
            group->addButton(radio, id);
            sharedLayout->addWidget(radio, row, column++);
        }
        return group;
    };
    m_viewSharedGroup = accessRow(0, QStringLiteral("eD2K:"));
    m_ed3kBrowseGroup = accessRow(1, QStringLiteral("ed3k:"));
    m_ed3kBrowseAnonCheck = new QCheckBox(tr("Also show files I share anonymously (ed3k)"), sharedGroup);
    m_ed3kBrowseAnonCheck->setToolTip(tr("Files shared under your anonymous key are left out of your list. If you show them, "
                                         "everyone who may see the list learns that you are the one sharing them."));
    sharedLayout->addWidget(m_ed3kBrowseAnonCheck, 2, 1, 1, 4);
    sharedLayout->setColumnStretch(4, 1);
    connect(m_ed3kBrowseGroup, &QButtonGroup::idToggled, this,
            [this] { m_ed3kBrowseAnonCheck->setEnabled(m_ed3kBrowseGroup->checkedId() > 0); });

    layout->addWidget(sharedGroup);

    // --- Protocol Obfuscation group ---
    auto* obfuscGroup = new QGroupBox(tr("Protocol Obfuscation"), page);
    auto* obfuscLayout = new QVBoxLayout(obfuscGroup);

    m_cryptLayerRequestedCheck = new QCheckBox(tr("Enable protocol obfuscation"), obfuscGroup);
    obfuscLayout->addWidget(m_cryptLayerRequestedCheck);

    m_cryptLayerRequiredCheck = new QCheckBox(
        tr("Allow obfuscated connections only (not recommended)"), obfuscGroup);
    obfuscLayout->addWidget(m_cryptLayerRequiredCheck);

    m_cryptLayerDisableCheck = new QCheckBox(
        tr("Disable support for obfuscated connections"), obfuscGroup);
    obfuscLayout->addWidget(m_cryptLayerDisableCheck);

    m_natTraversalStrictObfuscationCheck = new QCheckBox(
        tr("Never send unobfuscated NAT traversal (QUIC) packets"), obfuscGroup);
    m_natTraversalStrictObfuscationCheck->setToolTip(
        tr("Low ID to Low ID transfers over QUIC are always obfuscated when possible. If the other "
           "client cannot read them, eMule falls back to unobfuscated packets after 2 seconds. "
           "Check this to fail such transfers instead, e.g. on networks that block QUIC."));
    obfuscLayout->addWidget(m_natTraversalStrictObfuscationCheck);

    layout->addWidget(obfuscGroup);

    // --- Miscellaneous group ---
    auto* miscGroup = new QGroupBox(tr("Miscellaneous"), page);
    auto* miscLayout = new QVBoxLayout(miscGroup);

    m_useSecureIdentCheck = new QCheckBox(tr("Use secure identification"), miscGroup);
    miscLayout->addWidget(m_useSecureIdentCheck);

    auto* unprivCheck = new QCheckBox(tr("Run eMule as unprivileged user"), miscGroup);
    unprivCheck->setEnabled(false); // not applicable to Qt
    miscLayout->addWidget(unprivCheck);

    m_enableSearchResultFilterCheck = new QCheckBox(
        tr("Enable spam filter for search results"), miscGroup);
    miscLayout->addWidget(m_enableSearchResultFilterCheck);

    layout->addWidget(miscGroup);

    // --- Anti-Leecher group (specialdlp, eMule Xtreme DLP) ---
    auto* leechGroup = new QGroupBox(tr("Anti-Leecher"), page);
    auto* leechLayout = new QVBoxLayout(leechGroup);

    auto* leechRow = new QHBoxLayout;
    m_antiLeecherCheck = new QCheckBox(tr("Ban leechers with DLP rules:"), leechGroup);
    leechRow->addWidget(m_antiLeecherCheck);
    m_antiLeecherLevelCombo = new QComboBox(leechGroup);
    // Index = antiLeecherLevel
    m_antiLeecherLevelCombo->addItems({tr("Lite"), tr("Strict"), tr("Strict + Chinese")});
    m_antiLeecherLevelCombo->setItemData(0, tr("Bans hard leechers, soft leechers only lose queue score"),
                                         Qt::ToolTipRole);
    m_antiLeecherLevelCombo->setItemData(1, tr("Bans hard and soft leechers"), Qt::ToolTipRole);
    m_antiLeecherLevelCombo->setItemData(2, tr("Strict, and also bans VeryCD and easyMule mods"),
                                         Qt::ToolTipRole);
    leechRow->addWidget(m_antiLeecherLevelCombo);
    leechRow->addStretch();
    leechLayout->addLayout(leechRow);

    m_antiLeecherStatusLabel = new QLabel(leechGroup);
    m_antiLeecherStatusLabel->setEnabled(false);   // greyed, like MFC static info text
    leechLayout->addWidget(m_antiLeecherStatusLabel);

    // WiZaRd's ClientAnalyzer: behaviour score per user hash, times the credit ratio
    m_clientAnalyzerCheck = new QCheckBox(tr("Score clients by their behaviour (Client Analyzer)"), leechGroup);
    m_clientAnalyzerCheck->setToolTip(
        tr("Lowers the queue score of clients that reask too fast, take sources without giving, "
           "spam, fake their file status or let sessions fail, and raises it for clients that "
           "upload to you. Uses the DLP rules for nick and mod thieves. Kept in clientanalyzer.met."));
    leechLayout->addWidget(m_clientAnalyzerCheck);

    connect(m_antiLeecherCheck, &QCheckBox::toggled, m_antiLeecherLevelCombo, &QComboBox::setEnabled);

    layout->addWidget(leechGroup);
    layout->addStretch();

    return page;
}

// ---------------------------------------------------------------------------
// Statistics page
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createStatisticsPage()
{
    auto* page = new QWidget(this);
    auto* mainLayout = new QVBoxLayout(page);

    // The palette the user is editing. It lives in uistate.yml, not preferences.yml:
    // these colours only ever paint in this process, and the daemon owns the prefs file.
    m_statsColors = theUiState.statsColors();

    // --- Graphs group ---
    auto* graphsGroup = new QGroupBox(tr("Graphs"), page);
    auto* graphsLayout = new QVBoxLayout(graphsGroup);

    // Graph update delay slider
    m_statsGraphUpdateLabel = new QLabel(tr("Update delay: 3 sec"), graphsGroup);
    m_statsGraphUpdateSlider = new QSlider(Qt::Horizontal, graphsGroup);
    m_statsGraphUpdateSlider->setRange(0, 200);
    m_statsGraphUpdateSlider->setValue(3);
    m_statsGraphUpdateSlider->setTickInterval(10);
    m_statsGraphUpdateSlider->setTickPosition(QSlider::TicksBelow);
    connect(m_statsGraphUpdateSlider, &QSlider::valueChanged, this, [this](int val) {
        m_statsGraphUpdateLabel->setText(val > 0
            ? tr("Update delay: %1 sec").arg(val)
            : tr("Update delay: disabled"));
        markDirty();
    });
    graphsLayout->addWidget(m_statsGraphUpdateLabel);
    graphsLayout->addWidget(m_statsGraphUpdateSlider);

    // Average time slider
    m_statsAvgTimeLabel = new QLabel(tr("Time for average graph: 5 mins"), graphsGroup);
    m_statsAvgTimeSlider = new QSlider(Qt::Horizontal, graphsGroup);
    m_statsAvgTimeSlider->setRange(1, 100);
    m_statsAvgTimeSlider->setValue(5);
    m_statsAvgTimeSlider->setTickInterval(5);
    m_statsAvgTimeSlider->setTickPosition(QSlider::TicksBelow);
    connect(m_statsAvgTimeSlider, &QSlider::valueChanged, this, [this](int val) {
        m_statsAvgTimeLabel->setText(tr("Time for average graph: %1 mins").arg(val));
        markDirty();
    });
    graphsLayout->addWidget(m_statsAvgTimeLabel);
    graphsLayout->addWidget(m_statsAvgTimeSlider);

    // Colors sub-group
    auto* colorsGroup = new QGroupBox(tr("Colors"), graphsGroup);
    auto* colorsLayout = new QVBoxLayout(colorsGroup);

    // Color selector row. The entry order and the index behind each entry are MFC's
    // (srchybrid/PPgStats.cpp:207-238) — the list is grouped for reading, so the index
    // must ride along as item data rather than being the row number.
    auto* colorRow = new QHBoxLayout;
    m_statsColorSelector = new QComboBox(colorsGroup);
    const std::array<std::pair<QString, int>, UiState::kStatsColorCount> colorEntries = {{
        {tr("Background"), 0},
        {tr("Grid"), 1},
        {tr("Download Session"), 4},
        {tr("Download Average"), 3},
        {tr("Download Current"), 2},
        {tr("Download Usenet"), 15},
        {tr("Download BitTorrent"), 16},
        {tr("Download ed3k"), 18},
        {tr("Download Hoster"), 20},
        {tr("Download Hoster Proxy"), 21},
        {tr("Upload Session"), 7},
        {tr("Upload Average"), 6},
        {tr("Upload Current"), 5},
        {tr("Upload Slots (no overhead)"), 14},
        {tr("Upload Friend Slots"), 13},
        {tr("Upload BitTorrent"), 17},
        {tr("Upload ed3k"), 19},
        {tr("Upload Hoster Proxy"), 22},
        {tr("Active Connections"), 8},
        {tr("Active Uploads"), 10},
        {tr("Total Uploads"), 9},
        {tr("Active Downloads"), 12},
        {tr("Icon Bar"), 11},
    }};
    for (const auto& [label, index] : colorEntries)
        m_statsColorSelector->addItem(label, index);

    m_statsColorBtn = new QPushButton(colorsGroup);
    m_statsColorBtn->setFixedSize(48, 24);
    m_statsColorBtn->setFlat(true);
    m_statsColorBtn->setAutoFillBackground(true);

    auto* defaultBtn = new QPushButton(tr("Default"), colorsGroup);
    defaultBtn->setToolTip(tr("Restore this colour to the eMule default"));

    auto selectedColorIndex = [this]() {
        const QVariant data = m_statsColorSelector->currentData();
        const int idx = data.isValid() ? data.toInt() : -1;
        return (idx >= 0 && idx < UiState::kStatsColorCount) ? idx : -1;
    };

    auto updateColorBtn = [this, selectedColorIndex]() {
        const int idx = selectedColorIndex();
        if (idx < 0)
            return;
        const QColor& c = m_statsColors[static_cast<size_t>(idx)];
        // An invalid colour is the tray meter's "follow the system theme" state; it has
        // no swatch to show, so the button says so instead.
        m_statsColorBtn->setText(c.isValid() ? QString() : tr("Auto"));
        m_statsColorBtn->setStyleSheet(c.isValid()
            ? QStringLiteral("background-color: %1; border: 1px solid gray;").arg(c.name())
            : QStringLiteral("border: 1px solid gray;"));
    };
    connect(m_statsColorSelector, &QComboBox::currentIndexChanged, this, updateColorBtn);
    connect(m_statsColorBtn, &QPushButton::clicked, this,
            [this, updateColorBtn, selectedColorIndex]() {
        const int idx = selectedColorIndex();
        if (idx < 0)
            return;
        const QColor current = m_statsColors[static_cast<size_t>(idx)];
        const QColor chosen = QColorDialog::getColor(
            current.isValid() ? current : QColor(Qt::white), this, tr("Select Color"));
        if (chosen.isValid()) {
            m_statsColors[static_cast<size_t>(idx)] = chosen;
            updateColorBtn();
            markDirty();
        }
    });
    connect(defaultBtn, &QPushButton::clicked, this,
            [this, updateColorBtn, selectedColorIndex]() {
        const int idx = selectedColorIndex();
        if (idx < 0)
            return;
        m_statsColors[static_cast<size_t>(idx)] =
            UiState::defaultStatsColors()[static_cast<size_t>(idx)];
        updateColorBtn();
        markDirty();
    });
    updateColorBtn();

    colorRow->addWidget(m_statsColorSelector, 1);
    colorRow->addWidget(m_statsColorBtn);
    colorRow->addWidget(defaultBtn);
    colorsLayout->addLayout(colorRow);

    // Fill graphs checkbox
    m_statsFillGraphsCheck = new QCheckBox(tr("Draw filled graphs"), colorsGroup);
    connect(m_statsFillGraphsCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    colorsLayout->addWidget(m_statsFillGraphsCheck);

    // Connections Y-axis scale
    auto* yScaleRow = new QHBoxLayout;
    yScaleRow->addStretch();
    yScaleRow->addWidget(new QLabel(tr("Connections statistics Y-axis scale:"), colorsGroup));
    m_statsYScaleSpin = new QSpinBox(colorsGroup);
    m_statsYScaleSpin->setRange(0, 1000);
    m_statsYScaleSpin->setValue(100);
    connect(m_statsYScaleSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    yScaleRow->addWidget(m_statsYScaleSpin);
    colorsLayout->addLayout(yScaleRow);

    // Active connections ratio
    auto* ratioRow = new QHBoxLayout;
    ratioRow->addStretch();
    ratioRow->addWidget(new QLabel(tr("Active connections ratio:"), colorsGroup));
    m_statsRatioCombo = new QComboBox(colorsGroup);
    m_statsRatioCombo->addItems({
        QStringLiteral("1:1"), QStringLiteral("1:2"), QStringLiteral("1:3"),
        QStringLiteral("1:4"), QStringLiteral("1:5"), QStringLiteral("1:10"),
        QStringLiteral("1:20")
    });
    connect(m_statsRatioCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::markDirty);
    ratioRow->addWidget(m_statsRatioCombo);
    colorsLayout->addLayout(ratioRow);

    graphsLayout->addWidget(colorsGroup);
    mainLayout->addWidget(graphsGroup);

    // --- Statistics Tree group ---
    auto* treeGroup = new QGroupBox(tr("Statistics Tree"), page);
    auto* treeLayout = new QVBoxLayout(treeGroup);

    m_statsTreeUpdateLabel = new QLabel(tr("Update delay: 5 sec"), treeGroup);
    m_statsTreeUpdateSlider = new QSlider(Qt::Horizontal, treeGroup);
    m_statsTreeUpdateSlider->setRange(0, 200);
    m_statsTreeUpdateSlider->setValue(5);
    m_statsTreeUpdateSlider->setTickInterval(10);
    m_statsTreeUpdateSlider->setTickPosition(QSlider::TicksBelow);
    connect(m_statsTreeUpdateSlider, &QSlider::valueChanged, this, [this](int val) {
        m_statsTreeUpdateLabel->setText(val > 0
            ? tr("Update delay: %1 sec").arg(val)
            : tr("Update delay: disabled"));
        markDirty();
    });
    treeLayout->addWidget(m_statsTreeUpdateLabel);
    treeLayout->addWidget(m_statsTreeUpdateSlider);

    mainLayout->addWidget(treeGroup);
    mainLayout->addStretch();

    // Set initial color button
    updateColorBtn();

    return page;
}

// ---------------------------------------------------------------------------
// Web Interface page — matches MFC "Options Web Interface.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createWebInterfacePage()
{
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);

    // --- General group ---
    auto* generalGroup = new QGroupBox(tr("General"));
    auto* generalLayout = new QVBoxLayout(generalGroup);

    m_webEnabledCheck = new QCheckBox(tr("Enabled"));
    generalLayout->addWidget(m_webEnabledCheck);

    m_webRestApiCheck = new QCheckBox(tr("Enable REST API"));
    m_webRestApiCheck->setToolTip(tr("Serves /api/v1 with its description and a playground "
                                     "at /api/v1/docs. Calls need the API key."));
    generalLayout->addWidget(m_webRestApiCheck);

    // corsAllowedOrigins entry of the website; REST API only
    auto* playgroundLayout = new QHBoxLayout;
    playgroundLayout->addSpacing(20);
    m_webPlaygroundCheck = new QCheckBox(tr("Allow the API playground on emule-qt.org"));
    m_webPlaygroundCheck->setToolTip(tr("Lets the page emule-qt.org/pub/api/ call this core from your browser. "
                                        "Calls still need the API key."));
    playgroundLayout->addWidget(m_webPlaygroundCheck);
    playgroundLayout->addStretch(1);
    generalLayout->addLayout(playgroundLayout);

    // Its own switch: an AI assistant can be let in without opening the REST API.
    auto* mcpLayout = new QHBoxLayout;
    m_webMcpCheck = new QCheckBox(tr("Enable MCP server for AI assistants"));
    m_webMcpCheck->setToolTip(tr("Serves the Model Context Protocol at /mcp on the same port, "
                                 "with the same API key. Independent of the REST API."));
    mcpLayout->addWidget(m_webMcpCheck);
    m_webMcpReadOnlyCheck = new QCheckBox(tr("Read-only"));
    m_webMcpReadOnlyCheck->setToolTip(tr("Assistants can look at everything but change nothing."));
    mcpLayout->addWidget(m_webMcpReadOnlyCheck);
    mcpLayout->addStretch(1);
    generalLayout->addLayout(mcpLayout);

    m_webGzipCheck = new QCheckBox(tr("Gzip compression"));
    generalLayout->addWidget(m_webGzipCheck);

    m_webUPnPCheck = new QCheckBox(tr("Include port into UPnP setup"));
    generalLayout->addWidget(m_webUPnPCheck);

    // Port row
    auto* portLayout = new QHBoxLayout;
    portLayout->addWidget(new QLabel(tr("Port:")));
    m_webPortSpin = new QSpinBox;
    m_webPortSpin->setRange(1, 65535);
    m_webPortSpin->setValue(4711);
    portLayout->addWidget(m_webPortSpin);
    portLayout->addSpacing(12);
    portLayout->addWidget(new QLabel(tr("Listen address:")));
    // Same list as the Connection page's interface pick, one entry per address
    // (the web server binds one address). Filled from GetNetworkInterfaces.
    m_webListenCombo = new QComboBox;
    m_webListenCombo->setEditable(true);
    m_webListenCombo->setInsertPolicy(QComboBox::NoInsert);
    m_webListenCombo->addItem(tr("Any"), QString());
    m_webListenCombo->setToolTip(tr("Address the web server listens on. Any: every interface, "
                                    "reachable from other hosts. 127.0.0.1: this computer only. "
                                    "Pick one from the list or type an IP address."));
    portLayout->addWidget(m_webListenCombo, 1);
    generalLayout->addLayout(portLayout);

    // Template row
    auto* tmplLayout = new QHBoxLayout;
    tmplLayout->addWidget(new QLabel(tr("Template:")));
    m_webTemplateEdit = new QLineEdit;
    tmplLayout->addWidget(m_webTemplateEdit, 1);
    m_webTemplateBrowseBtn = new QPushButton(tr("..."));
    m_webTemplateBrowseBtn->setFixedWidth(30);
    tmplLayout->addWidget(m_webTemplateBrowseBtn);
    generalLayout->addLayout(tmplLayout);

    // Reload button (right-aligned)
    auto* reloadLayout = new QHBoxLayout;
    reloadLayout->addStretch();
    m_webTemplateReloadBtn = new QPushButton(tr("Reload"));
    reloadLayout->addWidget(m_webTemplateReloadBtn);
    generalLayout->addLayout(reloadLayout);

    // Session timeout row
    auto* sessionLayout = new QHBoxLayout;
    sessionLayout->addWidget(new QLabel(tr("Session Time out:")));
    m_webSessionTimeoutSpin = new QSpinBox;
    m_webSessionTimeoutSpin->setRange(1, 60);
    m_webSessionTimeoutSpin->setValue(5);
    sessionLayout->addWidget(m_webSessionTimeoutSpin);
    sessionLayout->addWidget(new QLabel(tr("minutes")));
    sessionLayout->addStretch();
    generalLayout->addLayout(sessionLayout);

    // HTTPS row
    auto* httpsLayout = new QHBoxLayout;
    m_webHttpsCheck = new QCheckBox(tr("Use HTTPS"));
    httpsLayout->addWidget(m_webHttpsCheck);
    m_webCreateCertBtn = new QPushButton(tr("Create new certificate"));
    httpsLayout->addWidget(m_webCreateCertBtn);
    httpsLayout->addStretch();
    generalLayout->addLayout(httpsLayout);

    // Certificate row
    auto* certLayout = new QHBoxLayout;
    certLayout->addWidget(new QLabel(tr("Certificate:")));
    m_webCertEdit = new QLineEdit;
    certLayout->addWidget(m_webCertEdit, 1);
    m_webCertBrowseBtn = new QPushButton(tr("..."));
    m_webCertBrowseBtn->setFixedWidth(30);
    certLayout->addWidget(m_webCertBrowseBtn);
    generalLayout->addLayout(certLayout);

    // Key row
    auto* keyLayout = new QHBoxLayout;
    keyLayout->addWidget(new QLabel(tr("Key:")));
    m_webKeyEdit = new QLineEdit;
    keyLayout->addWidget(m_webKeyEdit, 1);
    m_webKeyBrowseBtn = new QPushButton(tr("..."));
    m_webKeyBrowseBtn->setFixedWidth(30);
    keyLayout->addWidget(m_webKeyBrowseBtn);
    generalLayout->addLayout(keyLayout);

    // REST API Key row
    auto* apiKeyLayout = new QHBoxLayout;
    apiKeyLayout->addWidget(new QLabel(tr("REST API Key:")));
    m_webApiKeyEdit = new QLineEdit;
    apiKeyLayout->addWidget(m_webApiKeyEdit, 1);
    generalLayout->addLayout(apiKeyLayout);

    layout->addWidget(generalGroup);

    // --- Administrator group ---
    auto* adminGroup = new QGroupBox(tr("Administrator"));
    auto* adminLayout = new QVBoxLayout(adminGroup);

    auto* adminPwLayout = new QHBoxLayout;
    adminPwLayout->addWidget(new QLabel(tr("Password:")));
    m_webAdminPasswordEdit = new QLineEdit;
    m_webAdminPasswordEdit->setEchoMode(QLineEdit::Password);
    adminPwLayout->addWidget(m_webAdminPasswordEdit, 1);
    adminLayout->addLayout(adminPwLayout);

    m_webAdminHiLevCheck = new QCheckBox(tr("Allow exit eMule, reboot and shutdown"));
    adminLayout->addWidget(m_webAdminHiLevCheck);

    layout->addWidget(adminGroup);

    // --- Guest group ---
    auto* guestGroup = new QGroupBox(tr("Guest"));
    auto* guestLayout = new QVBoxLayout(guestGroup);

    m_webGuestEnabledCheck = new QCheckBox(tr("Enabled"));
    guestLayout->addWidget(m_webGuestEnabledCheck);

    auto* guestPwLayout = new QHBoxLayout;
    guestPwLayout->addWidget(new QLabel(tr("Password:")));
    m_webGuestPasswordEdit = new QLineEdit;
    m_webGuestPasswordEdit->setEchoMode(QLineEdit::Password);
    guestPwLayout->addWidget(m_webGuestPasswordEdit, 1);
    guestLayout->addLayout(guestPwLayout);

    layout->addWidget(guestGroup);

    // webservices.dat, also reachable via Tools › Links
    auto* webServicesRow = new QHBoxLayout;
    auto* webServicesBtn = new QPushButton(tr("Edit Web Services..."));
    connect(webServicesBtn, &QPushButton::clicked, this, [this] {
        TextFileEditDialog::editWebServices(m_ipc, this);
    });
    webServicesRow->addWidget(webServicesBtn);
    auto* phoneAppBtn = new QPushButton(tr("Install Phone App..."));
    phoneAppBtn->setToolTip(tr("Opens the qDonkey page in your browser"));
    connect(phoneAppBtn, &QPushButton::clicked, this, [] {
        QDesktopServices::openUrl(QUrl(QStringLiteral("https://emule-qt.org/features/qdonkey/")));
    });
    webServicesRow->addWidget(phoneAppBtn);
    webServicesRow->addStretch();
    layout->addLayout(webServicesRow);
    layout->addStretch();

    // --- Enable/disable logic ---
    // The web server (UI) and the REST API are independent checkboxes — neither
    // greys the other. updateWebEnabledStates() only greys sub-controls that have
    // no effect for the current selection. Anything that changes which controls
    // are relevant (either top-level checkbox, HTTPS, guest) re-runs it.
    connect(m_webEnabledCheck, &QCheckBox::toggled, this, [this] {
        updateWebEnabledStates();
        markDirty();
    });
    connect(m_webRestApiCheck, &QCheckBox::toggled, this, [this] {
        updateWebEnabledStates();
        markDirty();
    });
    connect(m_webMcpCheck, &QCheckBox::toggled, this, [this] {
        updateWebEnabledStates();
        markDirty();
    });
    connect(m_webMcpReadOnlyCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_webPlaygroundCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_webHttpsCheck, &QCheckBox::toggled, this, [this] {
        updateWebEnabledStates();
        markDirty();
    });
    connect(m_webGuestEnabledCheck, &QCheckBox::toggled, this, [this] {
        updateWebEnabledStates();
        markDirty();
    });

    // The template is read once when the web server starts, so an edit to the
    // live .tmpl needs either a daemon restart or this. Only the content is
    // re-read: a changed path is a config change and goes through Apply.
    connect(m_webTemplateReloadBtn, &QPushButton::clicked, this, [this] {
        if (!m_ipc)
            return;
        m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::ReloadWebTemplate),
                           [](const Ipc::IpcMessage& resp) {
                               if (!resp.isValid())
                                   return;   // connection dropped: neither reloaded nor refused
                               StatusBarNotifier::post(
                                   resp.fieldBool(0)
                                       ? OptionsDialog::tr("Web template reloaded")
                                       : OptionsDialog::tr("Web template reload failed"),
                                   4000);
                           });
    });

    // Browse buttons
    connect(m_webTemplateBrowseBtn, &QPushButton::clicked, this, [this] {
        auto path = FileDialogs::openFile(
            this, QStringLiteral("webTemplate"), tr("Select Template File"),
            tr("Template files (*.tmpl);;All files (*)"), m_webTemplateEdit->text());
        if (!path.isEmpty()) {
            m_webTemplateEdit->setText(path);
            markDirty();
        }
    });
    connect(m_webCertBrowseBtn, &QPushButton::clicked, this, [this] {
        auto path = FileDialogs::openFile(
            this, QStringLiteral("webCertificate"), tr("Select Certificate File"),
            tr("PEM files (*.pem *.crt);;All files (*)"), m_webCertEdit->text());
        if (!path.isEmpty()) {
            m_webCertEdit->setText(path);
            markDirty();
        }
    });
    connect(m_webKeyBrowseBtn, &QPushButton::clicked, this, [this] {
        auto path = FileDialogs::openFile(
            this, QStringLiteral("webKey"), tr("Select Key File"), tr("PEM files (*.pem *.key);;All files (*)"),
            m_webKeyEdit->text());
        if (!path.isEmpty()) {
            m_webKeyEdit->setText(path);
            markDirty();
        }
    });

    // Create certificate button
    connect(m_webCreateCertBtn, &QPushButton::clicked, this, [this] {
        // Generate a self-signed cert using OpenSSL CLI
        QString certPath = FileDialogs::saveFile(
            this, QStringLiteral("webCertificateSave"), tr("Save Certificate"), QString(),
            tr("PEM files (*.pem)"));
        if (certPath.isEmpty())
            return;
        QString keyPath = certPath;
        keyPath.replace(QStringLiteral(".pem"), QStringLiteral("_key.pem"));
        if (keyPath == certPath)
            keyPath += QStringLiteral("_key.pem");

        // was: waitForFinished(10000), the window frozen while the key was made
        // Not the dialog's child: ~QProcess kills, waits and emits finished() into a dialog
        // half gone. Closed meanwhile, the key is still made where the user said.
        auto* proc = new QProcess(qApp);
        m_webCertProcess = proc;
        updateWebEnabledStates();
        const auto done = [this, proc, certPath, keyPath](bool ok) {
            if (m_webCertProcess != proc)
                return;   // finished and errorOccurred may both come
            m_webCertProcess = nullptr;
            updateWebEnabledStates();   // the button again
            if (!ok) {
                logWarning(QStringLiteral("Cannot create the web server certificate: %1").arg(proc->errorString()));
                return;
            }
            m_webCertEdit->setText(certPath);
            m_webKeyEdit->setText(keyPath);
            markDirty();
        };
        connect(proc, &QProcess::finished, this, [done](int code, QProcess::ExitStatus status) {
            done(status == QProcess::NormalExit && code == 0);
        });
        connect(proc, &QProcess::errorOccurred, this, [done](QProcess::ProcessError) { done(false); });
        connect(proc, &QProcess::finished, proc, &QObject::deleteLater);
        connect(proc, &QProcess::errorOccurred, proc, [proc](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart)
                proc->deleteLater();   // no finished()
        });
        constexpr int kCertTimeoutMs = 30'000;
        QTimer::singleShot(kCertTimeoutMs, proc, &QProcess::kill);
        proc->setStandardInputFile(QProcess::nullDevice());   // a question would wait forever
        proc->start(QStringLiteral("openssl"), {
            QStringLiteral("req"), QStringLiteral("-x509"),
            QStringLiteral("-newkey"), QStringLiteral("rsa:2048"),
            QStringLiteral("-keyout"), keyPath,
            QStringLiteral("-out"), certPath,
            QStringLiteral("-days"), QStringLiteral("3650"),
            QStringLiteral("-nodes"),
            QStringLiteral("-subj"), QStringLiteral("/CN=eMule Web Server")
        });
    });

    // Mark dirty for all editable controls. m_webEnabledCheck and
    // m_webRestApiCheck are wired above (they also refresh enable states).
    for (auto* cb : {m_webGzipCheck, m_webUPnPCheck, m_webAdminHiLevCheck})
        connect(cb, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    for (auto* le : {m_webTemplateEdit, m_webCertEdit, m_webKeyEdit, m_webApiKeyEdit,
                     m_webAdminPasswordEdit, m_webGuestPasswordEdit})
        connect(le, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_webListenCombo, &QComboBox::currentTextChanged, this, &OptionsDialog::markDirty);
    for (auto* sb : {m_webPortSpin, m_webSessionTimeoutSpin})
        connect(sb, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);

    // Initial state
    updateWebEnabledStates();

    return page;
}

// ---------------------------------------------------------------------------
// Extended page — matches MFC "Options Extended*.png" (PPgTweaks)
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Usenet — news server accounts
//
// The list travels over GetNewsServers=720 / SetNewsServers=721 rather than the
// generic preference map, because it carries credentials. Two rules follow from
// that and shape this page:
//
//   - The daemon never sends a password to the GUI, only `hasPassword`. The
//     password field therefore shows a placeholder, not a value, and a GUI
//     screenshot or an IPC log cannot leak a provider credential.
//   - An entry saved without a `password` field keeps the stored one. So the
//     field is only attached to an entry the user actually retyped.
// ---------------------------------------------------------------------------

namespace {

/// The "Test" button and the label that reports what the server said, as one
/// form row. Used by both the Usenet and the Indexers page -- same widget, same
/// two traps:
///
///  - The label has to be told its height follows its width. A word-wrapping
///    QLabel reports a *one-line* minimum height, and QWidgetItem asks the size
///    policy rather than the widget, so without this a two-line error is laid
///    out as one line and the second line is painted outside the row. Caller
///    must opt the enclosing group box in too, or the chain breaks one level up.
///  - The stretch below only pays off on a form whose fields grow; QMacStyle
///    defaults QFormLayout to FieldsStayAtSizeHint, where it buys nothing.
/// QLayout::invalidate() does not reach nested layouts, and a QWidget only ever
/// invalidates its own. A row built as a layout inside a form therefore keeps a
/// stale cached height after one of its widgets changes.
void invalidateLayoutTree(QLayout* layout)
{
    if (!layout)
        return;

    for (int i = 0; i < layout->count(); ++i)
        invalidateLayoutTree(layout->itemAt(i)->layout());

    layout->invalidate();
}

void addTestRow(QFormLayout* form, QWidget* parent, QPushButton*& button,
                QLabel*& result)
{
    auto* row = new QHBoxLayout;
    button = new QPushButton(QObject::tr("Test"), parent);
    row->addWidget(button);

    result = new QLabel(parent);
    result->setWordWrap(true);
    result->setTextInteractionFlags(Qt::TextSelectableByMouse);
    DialogSizing::enableHeightForWidth(result);
    row->addWidget(result, 1);

    form->addRow(QString{}, row);
}

/// The same shape as addTestRow: a wrapping, selectable label with one button
/// beside it. Extracted rather than copied because the Usenet page now has two
/// of these and a third would be the point at which they drifted apart.
void addLabelledButtonRow(QFormLayout* form, QWidget* parent, const QString& caption,
                          const QString& buttonText, QPushButton*& button, QLabel*& result)
{
    auto* row = new QHBoxLayout;

    result = new QLabel(parent);
    result->setWordWrap(true);
    result->setTextInteractionFlags(Qt::TextSelectableByMouse);
    DialogSizing::enableHeightForWidth(result);
    row->addWidget(result, 1);

    button = new QPushButton(buttonText, parent);
    row->addWidget(button);

    form->addRow(caption, row);
}

} // namespace

QWidget* OptionsDialog::createUsenetPage()
{
    auto* page = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(page);
    pageLayout->setContentsMargins(4, 4, 4, 4);

    m_usenetEnabledCheck = new QCheckBox(tr("Enable Usenet downloads"), page);
    m_usenetEnabledCheck->setToolTip(
        tr("Gates automatic activity only. Adding a download by hand always works."));
    m_usenetSingleCheck = Ed3kOptionsPages::singleTransferCheck(tr("Usenet"), page);
    auto* enableRow = new QHBoxLayout;
    enableRow->addWidget(m_usenetEnabledCheck);
    enableRow->addWidget(m_usenetSingleCheck);
    enableRow->addStretch();
    pageLayout->addLayout(enableRow);

    // Split by *scope*, not by how advanced a setting looks: everything here belongs to
    // the one server highlighted in the table, everything on Usenet > Extended applies
    // to the whole Usenet engine. Anything else and a per-account field ends up on a page
    // with no account chooser on it, reading as global.
    //
    // The account body scrolls on its own so the enable row stays put; that is why
    // setupPages() hands this page over as PageScroll::Self.
    auto* accountBody = new QWidget;
    auto* accountLayout = new QVBoxLayout(accountBody);
    accountLayout->setContentsMargins(0, 0, 0, 0);
    DialogSizing::enableHeightForWidth(accountBody);
    auto* accountArea = new ContentScrollArea(page);
    accountArea->setWidget(accountBody);
    pageLayout->addWidget(accountArea, 1);

    // Engine-wide settings: own sidebar page (as ed3k > Extended), built here since the
    // wiring below spans both pages. setupPages() adds it with the default scroll wrapper.
    m_usenetExtendedPage = new QWidget(this);
    auto* advancedLayout = new QVBoxLayout(m_usenetExtendedPage);
    advancedLayout->setContentsMargins(4, 4, 4, 4);

    // -- Account list -------------------------------------------------------
    auto* serversGroup = new QGroupBox(tr("News servers"), page);
    auto* serversLayout = new QVBoxLayout(serversGroup);

    auto* table = new ListTreeWidget(serversGroup);
    m_usenetServerTable = table;
    m_usenetServerTable->setHeaderLabels(
        {tr("Name"), tr("Host"), tr("Port"), tr("Priority"), tr("Connections"), tr("Used")});
    m_usenetServerTable->setRootIsDecorated(false);
    m_usenetServerTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_usenetServerTable->setColumnCount(6);
    m_usenetServerTable->header()->setStretchLastSection(true);
    // Going from five columns to six makes QHeaderView reject the stored state
    // once, so widths fall back to these defaults a single time. That is the
    // whole cost; the layout persists again from the next run.
    // Six columns have to fit where five did, so Host and Name give up the room
    // rather than the table growing a horizontal scrollbar it never had. 0 for
    // the last: stretchLastSection owns it, and resizing a stretched section
    // fights the stretch instead of widening it.
    table->bindColumns(QStringLiteral("optionsUsenetServers"), {95, 130, 42, 52, 78, 0});
    CountryFlags::bindFlagColumn(m_usenetServerTable);
    giveListRoom(m_usenetServerTable, 5, ListGrowth::Capped);
    serversLayout->addWidget(m_usenetServerTable);

    auto* btnRow = new QHBoxLayout;
    btnRow->addStretch();
    m_usenetAddBtn = new QPushButton(tr("Add"), serversGroup);
    m_usenetRemoveBtn = new QPushButton(tr("Remove"), serversGroup);
    btnRow->addWidget(m_usenetAddBtn);
    btnRow->addWidget(m_usenetRemoveBtn);
    serversLayout->addLayout(btnRow);
    accountLayout->addWidget(serversGroup);

    // -- Details ------------------------------------------------------------
    auto* details = new QGroupBox(tr("Account"), page);
    // Prefix shared with the group below: tst_OptionsDialogSizing uses it to assert that
    // no per-account field has drifted onto the Advanced tab.
    details->setObjectName(QStringLiteral("usenetAccountIdentity"));
    auto* form = new QFormLayout(details);
    // Without this the fields keep their size hint on macOS and the test result
    // label never reaches the right edge, however much room the group box has.
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    DialogSizing::enableHeightForWidth(details);

    m_usenetEntryEnabledCheck = new QCheckBox(tr("Enabled"), details);
    form->addRow(m_usenetEntryEnabledCheck);

    m_usenetNameEdit = new QLineEdit(details);
    m_usenetNameEdit->setPlaceholderText(tr("Display name (optional)"));
    form->addRow(tr("Name:"), m_usenetNameEdit);

    m_usenetHostEdit = new QLineEdit(details);
    m_usenetHostEdit->setObjectName(QStringLiteral("usenetHost"));
    m_usenetHostEdit->setPlaceholderText(QStringLiteral("news.example.com"));
    form->addRow(tr("Host:"), m_usenetHostEdit);

    auto* portRow = new QHBoxLayout;
    m_usenetPortSpin = new QSpinBox(details);
    m_usenetPortSpin->setRange(1, 65535);
    m_usenetPortSpin->setValue(kDefaultNntpTlsPort);
    portRow->addWidget(m_usenetPortSpin);
    portRow->addSpacing(12);
    portRow->addWidget(new QLabel(tr("Encryption:"), details));
    m_usenetTlsCombo = new QComboBox(details);
    m_usenetTlsCombo->setObjectName(QStringLiteral("usenetTls"));
    // Order matches NntpTlsMode, so currentIndex() is the enum value.
    m_usenetTlsCombo->addItem(tr("None (119)"));
    m_usenetTlsCombo->addItem(tr("SSL/TLS (563)"));
    m_usenetTlsCombo->addItem(tr("STARTTLS"));
    m_usenetTlsCombo->setCurrentIndex(int(NntpTlsMode::Implicit));
    portRow->addWidget(m_usenetTlsCombo);
    portRow->addStretch();
    form->addRow(tr("Port:"), portRow);

    m_usenetUserEdit = new QLineEdit(details);
    form->addRow(tr("User:"), m_usenetUserEdit);

    m_usenetPassEdit = new QLineEdit(details);
    m_usenetPassEdit->setObjectName(QStringLiteral("usenetPassword"));
    m_usenetPassEdit->setEchoMode(QLineEdit::Password);
    form->addRow(tr("Password:"), m_usenetPassEdit);

    m_usenetConnSpin = new QSpinBox(details);
    m_usenetConnSpin->setRange(1, Preferences::kMaxUsenetConnections);
    m_usenetConnSpin->setValue(kDefaultMaxConnections);
    m_usenetConnSpin->setToolTip(
        tr("Never set this above what your provider allows — exceeding the limit "
           "gets the account throttled, not queued."));
    form->addRow(tr("Connections:"), m_usenetConnSpin);

    m_usenetLevelSpin = new QSpinBox(details);
    m_usenetLevelSpin->setRange(0, 99);
    m_usenetLevelSpin->setToolTip(
        tr("Lower is tried first. A higher level is only used for articles that "
           "every server below reported as missing — that is what makes a block "
           "or fill account worth having."));
    form->addRow(tr("Priority level:"), m_usenetLevelSpin);

    addTestRow(form, details, m_usenetTestBtn, m_usenetTestResult);

    accountLayout->addWidget(details);

    // -- Details, continued -------------------------------------------------
    // The same selected account, tuned rather than identified. Stays on this tab even
    // though these are the advanced fields: the table above is the only thing that says
    // *which* account they belong to, and a per-account form on the Advanced tab reads
    // as a global setting. Not titled "Account" twice -- two group boxes of that name in
    // one dialog is unreadable in a bug report.
    auto* advDetails = new QGroupBox(tr("Account options"), page);
    advDetails->setObjectName(QStringLiteral("usenetAccountTuning"));
    auto* advForm = new QFormLayout(advDetails);
    advForm->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    DialogSizing::enableHeightForWidth(advDetails);

    m_usenetRetentionSpin = new QSpinBox(advDetails);
    m_usenetRetentionSpin->setRange(0, 10000);
    m_usenetRetentionSpin->setSpecialValueText(tr("Unknown"));
    m_usenetRetentionSpin->setSuffix(tr(" days"));
    advForm->addRow(tr("Retention:"), m_usenetRetentionSpin);

    m_usenetGroupSpin = new QSpinBox(advDetails);
    m_usenetGroupSpin->setRange(0, 99);
    m_usenetGroupSpin->setSpecialValueText(tr("None"));
    m_usenetGroupSpin->setToolTip(
        tr("Accounts sharing a group number count as one for connection limits — "
           "use it when the same provider is reached through two host names, so "
           "the two entries cannot open twice what the plan allows."));
    advForm->addRow(tr("Connection group:"), m_usenetGroupSpin);

    m_usenetCertCombo = new QComboBox(advDetails);
    // Order matches NntpCertVerification.
    m_usenetCertCombo->addItem(tr("None — accept any certificate"));
    m_usenetCertCombo->addItem(tr("Minimal — allow a host name mismatch"));
    m_usenetCertCombo->addItem(tr("Strict"));
    m_usenetCertCombo->setCurrentIndex(int(NntpCertVerification::Strict));
    advForm->addRow(tr("Certificate check:"), m_usenetCertCombo);

    m_usenetOptionalCheck = new QCheckBox(
        tr("Optional — never fail a download on its own"), advDetails);
    advForm->addRow(m_usenetOptionalCheck);

    m_usenetJoinGroupCheck = new QCheckBox(
        tr("Send GROUP before fetching (only needed by a few old servers)"), advDetails);
    advForm->addRow(m_usenetJoinGroupCheck);

    m_usenetQuotaKindCombo = new QComboBox(advDetails);
    // Index order matches NntpQuotaKind, the convention the TLS and certificate
    // combos already use, so currentIndex() *is* the enum.
    m_usenetQuotaKindCombo->addItem(tr("Unmetered"));
    m_usenetQuotaKindCombo->addItem(tr("Monthly allowance"));
    m_usenetQuotaKindCombo->addItem(tr("Block account (prepaid)"));
    advForm->addRow(tr("Allowance:"), m_usenetQuotaKindCombo);

    m_usenetQuotaSpin = new QDoubleSpinBox(advDetails);
    m_usenetQuotaSpin->setRange(0.0, 1000000.0);
    m_usenetQuotaSpin->setDecimals(1);
    m_usenetQuotaSpin->setSuffix(tr(" GB"));
    m_usenetQuotaSpin->setSpecialValueText(tr("No limit"));
    m_usenetQuotaSpin->setToolTip(
        tr("Decimal GB, because that is what an invoice says — the 1024-based GB "
           "used elsewhere in eMule would put a 1000 GB plan 7% over.\n\n"
           "Set it slightly under your plan. The figure is measured here, so it "
           "reads a few percent below your provider's, and articles already in "
           "flight when the limit is reached still finish."));
    advForm->addRow(tr("Allowance size:"), m_usenetQuotaSpin);

    m_usenetQuotaDaySpin = new QSpinBox(advDetails);
    m_usenetQuotaDaySpin->setRange(1, 31);
    m_usenetQuotaDaySpin->setToolTip(
        tr("Your billing day — providers reset on the day you signed up, not on "
           "the 1st. A month shorter than this rolls over on its last day."));
    advForm->addRow(tr("Resets on day:"), m_usenetQuotaDaySpin);

    m_usenetQuotaFallThroughCheck = new QCheckBox(
        tr("When the allowance is spent, use the next priority level"), advDetails);
    m_usenetQuotaFallThroughCheck->setToolTip(
        tr("Off by default: block credit usually costs more per GB than the plan "
           "it would be covering, and spending it without being asked is the one "
           "thing a limit exists to prevent. Left off, downloads wait for the "
           "allowance instead — they are never failed and no article is ever "
           "given up on."));
    advForm->addRow(m_usenetQuotaFallThroughCheck);

    addLabelledButtonRow(advForm, advDetails, tr("Used:"), tr("Correct…"),
                         m_usenetUsageEditBtn, m_usenetUsageLabel);
    // One line, always. A QFormLayout row does not grow for a wrapped label, so
    // a second line is simply cut off — the detail lives in the tooltip instead.
    m_usenetUsageLabel->setWordWrap(false);

    accountLayout->addWidget(advDetails);
    accountLayout->addStretch();

    // -- Everything below is global -----------------------------------------
    // No account chooser on this tab, and none needed: none of it is per-account.
    auto* limitsGroup = new QGroupBox(tr("Downloading"), page);
    auto* limitsLayout = new QVBoxLayout(limitsGroup);

    auto* retryRow = new QHBoxLayout;
    retryRow->addWidget(new QLabel(tr("Retry a failed server after:"), limitsGroup));
    m_usenetRetrySpin = new QSpinBox(limitsGroup);
    m_usenetRetrySpin->setRange(0, 3600);
    m_usenetRetrySpin->setSuffix(tr(" s"));
    m_usenetRetrySpin->setSpecialValueText(tr("Never back off"));
    m_usenetRetrySpin->setToolTip(
        tr("Applies to every account: how long a server that refused or dropped a "
           "connection is passed over before it is tried again."));
    retryRow->addWidget(m_usenetRetrySpin);
    retryRow->addStretch();
    limitsLayout->addLayout(retryRow);

    auto* shareRow = new QHBoxLayout;
    shareRow->addWidget(new QLabel(tr("Share of the download limit:"), limitsGroup));
    m_usenetShareSpin = new QSpinBox(limitsGroup);
    m_usenetShareSpin->setRange(1, 99);
    m_usenetShareSpin->setSuffix(tr(" %"));
    m_usenetShareSpin->setToolTip(
        tr("How much of the global download limit Usenet may take while eD2K is "
           "also downloading. Whichever engine is idle lends its whole share to "
           "the other, so this only applies when both are busy."));
    shareRow->addWidget(m_usenetShareSpin);
    shareRow->addStretch();
    limitsLayout->addLayout(shareRow);

    auto* maxRow = new QHBoxLayout;
    maxRow->addWidget(new QLabel(tr("Max. download:"), limitsGroup));
    m_usenetMaxDownSpin = new QSpinBox(limitsGroup);
    m_usenetMaxDownSpin->setRange(0, 1000000);
    m_usenetMaxDownSpin->setSuffix(tr(" KB/s"));
    m_usenetMaxDownSpin->setSpecialValueText(tr("No limit"));
    m_usenetMaxDownSpin->setToolTip(
        tr("Usenet never goes above this, even with bandwidth to spare. "
           "At most the global limit."));
    maxRow->addWidget(m_usenetMaxDownSpin);
    maxRow->addStretch();
    limitsLayout->addLayout(maxRow);

    // same switch as Hoster › Downloading
    m_usenetDirectCheck = new QCheckBox(tr("Skip the bound network interface (VPN)"), limitsGroup);
    m_usenetDirectCheck->setToolTip(
        tr("Usenet server connections leave directly instead of through the network interface "
           "bound in Connection (e.g. a VPN, which can be much slower). The news server sees "
           "this computer's own address. P2P stays on the bound interface. A proxy set for "
           "Usenet is still used."));
    limitsLayout->addWidget(m_usenetDirectCheck);

    advancedLayout->addWidget(limitsGroup);

    // Before downloading, so it goes above "After downloading" rather than into
    // it: the question this answers is whether to spend anything at all.
    auto* addGroup = new QGroupBox(tr("When adding"), page);
    auto* addLayout = new QVBoxLayout(addGroup);

    auto* healthRow = new QHBoxLayout;
    healthRow->addWidget(new QLabel(tr("Check availability:"), addGroup));
    m_usenetHealthCombo = new QComboBox(addGroup);
    m_usenetHealthCombo->addItem(tr("Do not check"));
    m_usenetHealthCombo->addItem(tr("Sample one article per file"));
    m_usenetHealthCombo->addItem(tr("Check every article"));
    m_usenetHealthCombo->setToolTip(
        tr("Before downloading anything, ask your providers whether they still "
           "hold the release. It costs one small request per article asked "
           "about and no payload at all.\n\n"
           "Sampling asks about the first article of each file, which is "
           "usually enough: providers expire whole posts by date, so a file is "
           "almost always present or absent as a unit. Checking every article "
           "is certain but can mean tens of thousands of requests for a large "
           "release.\n\n"
           "The answer is never a verdict. Nothing here can stop an article "
           "being fetched — an article your providers deny may still arrive, "
           "and a release this pauses downloads normally when you resume it."));
    healthRow->addWidget(m_usenetHealthCombo);
    healthRow->addStretch();
    addLayout->addLayout(healthRow);

    auto* healthMinRow = new QHBoxLayout;
    healthMinRow->addWidget(new QLabel(tr("Pause below:"), addGroup));
    m_usenetHealthMinSpin = new QSpinBox(addGroup);
    m_usenetHealthMinSpin->setRange(0, 100);
    m_usenetHealthMinSpin->setSuffix(tr(" %"));
    m_usenetHealthMinSpin->setSpecialValueText(tr("never"));
    m_usenetHealthMinSpin->setToolTip(
        tr("A release that looks emptier than this is added paused, with the "
           "reason shown, so you decide rather than the guess. It is never "
           "failed and never refused.\n\n"
           "A shortfall the release's own PAR2 recovery volumes can cover does "
           "not pause it, however low the figure goes."));
    healthMinRow->addWidget(m_usenetHealthMinSpin);
    healthMinRow->addStretch();
    addLayout->addLayout(healthMinRow);

    m_usenetAutoPausedCheck =
        new QCheckBox(tr("Start automatic downloads paused"), addGroup);
    m_usenetAutoPausedCheck->setToolTip(
        tr("Applies to anything queued without you asking for it directly: the "
           "watch folder below, and feeds.\n\n"
           "With this on, an automatic download waits for you to press Resume, so "
           "a feed proposes rather than decides. Anything you add yourself starts "
           "normally either way."));
    addLayout->addWidget(m_usenetAutoPausedCheck);

    m_usenetSelectedFileOnlyCheck =
        new QCheckBox(tr("Download only the selected file of an NZB search result"), addGroup);
    m_usenetSelectedFileOnlyCheck->setToolTip(
        tr("Search results list an NZB once as a whole and once per file in it.\n\n"
           "With this on, downloading one file's row fetches only that file (with "
           "the rest of its archive set) and skips the others. Picking another file "
           "of the same NZB later adds it to the queued download.\n\n"
           "The Details window lets you choose the files either way."));
    addLayout->addWidget(m_usenetSelectedFileOnlyCheck);

    auto* propagationRow = new QHBoxLayout;
    propagationRow->addWidget(new QLabel(tr("Wait after posting:"), addGroup));
    m_usenetPropagationSpin = new QSpinBox(addGroup);
    m_usenetPropagationSpin->setRange(0, Preferences::kMaxUsenetPropagationDelayMinutes);
    m_usenetPropagationSpin->setSuffix(tr(" min"));
    m_usenetPropagationSpin->setSpecialValueText(tr("Off"));
    m_usenetPropagationSpin->setToolTip(
        tr("A release posted only minutes ago may not have reached your provider "
           "yet, so its articles look missing. It waits in the queue until its "
           "newest post is this old, then downloads."));
    propagationRow->addWidget(m_usenetPropagationSpin);
    propagationRow->addStretch();
    addLayout->addLayout(propagationRow);

    auto* episodeRow = new QHBoxLayout;
    episodeRow->addWidget(new QLabel(tr("Same TV episode again:"), addGroup));
    m_usenetEpisodeDupesCombo = new QComboBox(addGroup);
    m_usenetEpisodeDupesCombo->addItem(tr("Add it"));          // 0
    m_usenetEpisodeDupesCombo->addItem(tr("Refuse it"));       // 1
    m_usenetEpisodeDupesCombo->addItem(tr("Add it paused"));   // 2
    m_usenetEpisodeDupesCombo->setToolTip(
        tr("Another release of an episode already queued or downloaded (same show "
           "and S01E02, or the same air date). Feeds and the watch folder skip a "
           "refused one; when you add it yourself you are asked.\n\n"
           "PROPER, REPACK and REAL releases always pass."));
    episodeRow->addWidget(m_usenetEpisodeDupesCombo);
    episodeRow->addStretch();
    addLayout->addLayout(episodeRow);

    advancedLayout->addWidget(addGroup);

    // -- Download folder (usenetDownloadDir) --------------------------------
    auto* dlDirGroup = new QGroupBox(tr("Download folder"), page);
    auto* dlDirLayout = new QVBoxLayout(dlDirGroup);
    auto* dlDirRow = new QHBoxLayout;
    dlDirLayout->addLayout(dlDirRow);
    m_usenetDownloadDirEdit = new QLineEdit(dlDirGroup);
    m_usenetDownloadDirEdit->setPlaceholderText(tr("Incoming folder"));
    m_usenetDownloadDirEdit->setToolTip(
        tr("Leave empty to save Usenet downloads to the incoming folder. A category "
           "with a folder of its own still uses that one.\n\n"
           "This folder is shared like the incoming folder."));
    dlDirRow->addWidget(m_usenetDownloadDirEdit, 1);
    m_usenetDownloadDirBrowse = new QPushButton(tr("Browse…"), dlDirGroup);
    dlDirRow->addWidget(m_usenetDownloadDirBrowse);
    advancedLayout->addWidget(dlDirGroup);
    connect(m_usenetDownloadDirEdit, &QLineEdit::textEdited, this, &OptionsDialog::markDirty);
    connect(m_usenetDownloadDirBrowse, &QPushButton::clicked, this, [this] {
        const QString dir = FolderPickerDialog::getExistingDirectory(
            this, m_ipc, QStringLiteral("usenetDownloadDir"), tr("Usenet download folder"),
            m_usenetDownloadDirEdit->text());
        if (dir.isEmpty())
            return;
        m_usenetDownloadDirEdit->setText(dir);
        markDirty();
    });

    // -- Watch folder -------------------------------------------------------
    auto* watchGroup = new QGroupBox(tr("Watch folder"), page);
    auto* watchLayout = new QVBoxLayout(watchGroup);

    auto* watchIntro = new QLabel(
        tr("Any .nzb file left in this folder is queued and then moved into a "
           "_processed subfolder — or _failed, if it could not be read."),
        watchGroup);
    watchIntro->setWordWrap(true);
    watchLayout->addWidget(watchIntro);

    auto* watchRow = new QHBoxLayout;
    m_usenetWatchDirEdit = new QLineEdit(watchGroup);
    m_usenetWatchDirEdit->setPlaceholderText(tr("No folder is being watched"));
    m_usenetWatchDirEdit->setToolTip(
        tr("A file is only read once it has stopped changing, so a large .nzb "
           "still being copied in is left alone until it is complete.\n\n"
           "It cannot be inside your temp, incoming or configuration folders: "
           "the daemon writes there itself."));
    watchRow->addWidget(m_usenetWatchDirEdit, 1);
    m_usenetWatchDirBrowse = new QPushButton(tr("Browse…"), watchGroup);
    watchRow->addWidget(m_usenetWatchDirBrowse);
    watchLayout->addLayout(watchRow);

    advancedLayout->addWidget(watchGroup);

    // -- Desktop integration ------------------------------------------------
    {
        auto* desktopGroup = new QGroupBox(tr("Desktop"), page);
        auto* desktopLayout = new QVBoxLayout(desktopGroup);

        m_associateNzbCheck =
            new QCheckBox(tr("Open .nzb files with eMule Qt"), desktopGroup);
#ifdef Q_OS_MACOS
        m_associateNzbCheck->setToolTip(
            tr("Makes eMule Qt the default app for .nzb files, so double-clicking "
               "one queues it. Turning it off hands them to another app that opens "
               "them, if there is one."));
#else
        m_associateNzbCheck->setToolTip(
            tr("Claim .nzb files for this copy of eMule Qt, so double-clicking "
               "one queues it. The setting is for you alone and needs no "
               "administrator. Shown off when another program took them since: "
               "ticking it takes them back."));
#endif
        desktopLayout->addWidget(m_associateNzbCheck);
        advancedLayout->addWidget(desktopGroup);

        connect(m_associateNzbCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    }

    connect(m_usenetAutoPausedCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_usenetSelectedFileOnlyCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_usenetWatchDirEdit, &QLineEdit::textEdited, this, &OptionsDialog::markDirty);
    connect(m_usenetWatchDirBrowse, &QPushButton::clicked, this, [this] {
        const QString dir = FolderPickerDialog::getExistingDirectory(
            this, m_ipc, QStringLiteral("usenetWatchDir"), tr("Watch folder"), m_usenetWatchDirEdit->text());
        if (dir.isEmpty())
            return;
        m_usenetWatchDirEdit->setText(dir);
        markDirty();
    });

    auto* postGroup = new QGroupBox(tr("After downloading"), page);
    auto* postLayout = new QVBoxLayout(postGroup);

    m_usenetPar2Check = new QCheckBox(tr("Verify and repair with PAR2"), postGroup);
    m_usenetPar2Check->setToolTip(
        tr("Check the finished files against the release's PAR2 set and repair any "
           "damage from its recovery volumes. The recovery volumes are only "
           "downloaded when something actually needs repairing.\n\n"
           "With this off, a release with missing articles fails instead of being "
           "shared, because there is no way to tell whether it is intact."));
    postLayout->addWidget(m_usenetPar2Check);

    m_usenetRenameCheck = new QCheckBox(tr("Restore filenames from PAR2"), postGroup);
    m_usenetRenameCheck->setToolTip(
        tr("Obfuscated releases are posted under meaningless filenames. The PAR2 "
           "metadata carries the real ones, and without them the archives cannot "
           "be identified for unpacking either."));
    postLayout->addWidget(m_usenetRenameCheck);

    m_usenetDeobfuscateCheck =
        new QCheckBox(tr("Rename obfuscated files to the download name"), postGroup);
    m_usenetDeobfuscateCheck->setToolTip(
        tr("When neither PAR2 nor the archive gives the files real names, the biggest "
           "file (and the files named like it) gets the name of the download instead "
           "of a random string."));
    postLayout->addWidget(m_usenetDeobfuscateCheck);

    m_usenetSfvCheck = new QCheckBox(tr("Verify with SFV when there is no PAR2"), postGroup);
    m_usenetSfvCheck->setToolTip(
        tr("A release posted without a PAR2 set often comes with an .sfv file "
           "instead. Its checksums cannot repair anything, but a release they call "
           "damaged is not published."));
    postLayout->addWidget(m_usenetSfvCheck);

    m_usenetUnpackCheck = new QCheckBox(tr("Unpack archives"), postGroup);
    m_usenetUnpackCheck->setToolTip(
        tr("Extract RAR, 7z and ZIP volume sets once they have been verified.\n\n"
           "Password-protected archives need 7-Zip or unrar installed — eMule's "
           "own archive reader can only decrypt ZIP."));
    postLayout->addWidget(m_usenetUnpackCheck);

    m_usenetDirectUnpackCheck =
        new QCheckBox(tr("Unpack while downloading"), postGroup);
    m_usenetDirectUnpackCheck->setToolTip(
        tr("Extract each archive volume as soon as it finishes instead of waiting "
           "for the whole release, so the content is ready the moment the download "
           "is.\n\n"
           "It is the same extraction, moved earlier, so it costs no extra disk "
           "space. If the release turns out to need repairing, the result is "
           "discarded and it is unpacked again afterwards."));
    postLayout->addWidget(m_usenetDirectUnpackCheck);

    m_usenetEncryptedPreviewCheck =
        new QCheckBox(tr("Preview password-protected releases while downloading"), postGroup);
    m_usenetEncryptedPreviewCheck->setToolTip(
        tr("An encrypted archive cannot be read a piece at a time, so previewing "
           "one means decrypting it again from the first volume every time more "
           "of it arrives.\n\n"
           "Nothing runs unless a preview is actually open, and only RAR releases "
           "can do it at all — an incomplete 7z set decodes to nothing."));
    postLayout->addWidget(m_usenetEncryptedPreviewCheck);

    auto* unpackerRow = new QHBoxLayout;
    unpackerRow->addWidget(new QLabel(tr("Unpacker:"), postGroup));
    m_usenetUnpackerEdit = new QLineEdit(postGroup);
    m_usenetUnpackerEdit->setPlaceholderText(tr("automatic (7zz, 7z, unrar)"));
    m_usenetUnpackerEdit->setToolTip(
        tr("Path to a 7-Zip or unrar binary, for password-protected archives.\n\n"
           "Leave this empty to search the usual locations. Set it when eMule runs "
           "as a background service, whose search path is often much shorter than "
           "the one a terminal has."));
    unpackerRow->addWidget(m_usenetUnpackerEdit, 1);
    postLayout->addLayout(unpackerRow);

    m_usenetCleanupCheck =
        new QCheckBox(tr("Delete archives and PAR2 files after unpacking"), postGroup);
    m_usenetCleanupCheck->setToolTip(
        tr("Keep only the unpacked content. Turning this off roughly doubles the "
           "disk space a release uses and shares the archive volumes and recovery "
           "files with eD2K peers, who have no use for them."));
    postLayout->addWidget(m_usenetCleanupCheck);

    m_usenetShareCheck = new QCheckBox(tr("Share finished downloads on eD2K and Kad"), postGroup);
    m_usenetShareCheck->setToolTip(
        tr("Finished Usenet downloads land in the incoming folder (or the Usenet "
           "download folder), which is always shared, and ed3k shares them too when "
           "it is on.\n\n"
           "With this off they stay out of the share, also the ones downloaded "
           "before."));
    m_usenetShareCheck->setChecked(true);
    postLayout->addWidget(m_usenetShareCheck);

    auto* checksForm = new QFormLayout;
    m_usenetUnrepairableCombo = new QComboBox(postGroup);
    m_usenetUnrepairableCombo->addItem(tr("Keep downloading"));   // 0
    m_usenetUnrepairableCombo->addItem(tr("Pause it"));           // 1
    m_usenetUnrepairableCombo->addItem(tr("Fail it"));            // 2
    m_usenetUnrepairableCombo->setToolTip(
        tr("A release that has lost more than its recovery files could ever repair "
           "stops here instead of using up your allowance until the final check. "
           "The estimate only ever errs towards downloading.\n\n"
           "Resume downloads it anyway."));
    checksForm->addRow(tr("When a download cannot be repaired:"), m_usenetUnrepairableCombo);

    m_usenetUnwantedCombo = new QComboBox(postGroup);
    m_usenetUnwantedCombo->addItem(tr("Publish anyway"));   // 0
    m_usenetUnwantedCombo->addItem(tr("Pause it"));         // 1
    m_usenetUnwantedCombo->addItem(tr("Fail it"));          // 2
    m_usenetUnwantedCombo->setToolTip(
        tr("A movie or episode whose download contains programs or shortcuts is "
           "almost always a fake. Only releases with video or audio in them are "
           "checked, so software downloads are not affected.\n\n"
           "Resume publishes it anyway."));
    checksForm->addRow(tr("When a media release has unwanted files:"), m_usenetUnwantedCombo);

    m_usenetUnwantedEdit = new QLineEdit(postGroup);
    m_usenetUnwantedEdit->setToolTip(
        tr("File extensions, separated by commas. A video file that is not really a "
           "video counts as well. Leave this empty to turn the check off."));
    checksForm->addRow(tr("Unwanted file types:"), m_usenetUnwantedEdit);
    postLayout->addLayout(checksForm);

    advancedLayout->addWidget(postGroup);

    advancedLayout->addStretch();

    // -- Wiring -------------------------------------------------------------
    // Gates auto-start only, so it greys nothing -- see updateUsenetEnabledStates().
    connect(m_usenetEnabledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_usenetSingleCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_usenetRetrySpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_usenetShareSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_usenetMaxDownSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);

    for (QCheckBox* box : {m_usenetPar2Check, m_usenetRenameCheck, m_usenetUnpackCheck,
                           m_usenetDirectUnpackCheck, m_usenetEncryptedPreviewCheck,
                           m_usenetCleanupCheck, m_usenetSfvCheck, m_usenetDeobfuscateCheck,
                           m_usenetShareCheck, m_usenetDirectCheck}) {
        connect(box, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    }
    connect(m_usenetPropagationSpin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_usenetEpisodeDupesCombo, &QComboBox::currentIndexChanged, this,
            &OptionsDialog::markDirty);
    connect(m_usenetUnpackerEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(m_usenetUnrepairableCombo, &QComboBox::currentIndexChanged, this,
            &OptionsDialog::markDirty);
    connect(m_usenetUnwantedCombo, &QComboBox::currentIndexChanged, this,
            &OptionsDialog::markDirty);
    connect(m_usenetUnwantedEdit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    // A list nothing acts on is a list nobody should be editing.
    connect(m_usenetUnwantedCombo, &QComboBox::currentIndexChanged, this,
            [this](int index) { m_usenetUnwantedEdit->setEnabled(index > 0); });

    // Unpacking is what produces the payload; with it off there is nothing to
    // clean up around, and cleanup would only delete the files just downloaded.
    connect(m_usenetUnpackCheck, &QCheckBox::toggled, m_usenetCleanupCheck,
            &QWidget::setEnabled);
    // Same reasoning: unpacking early is still unpacking.
    connect(m_usenetUnpackCheck, &QCheckBox::toggled, m_usenetDirectUnpackCheck,
            &QWidget::setEnabled);
    // And previewing an encrypted set *is* unpacking it, one prefix at a time.
    connect(m_usenetUnpackCheck, &QCheckBox::toggled, m_usenetEncryptedPreviewCheck,
            &QWidget::setEnabled);

    connect(m_usenetHealthCombo, &QComboBox::currentIndexChanged, this,
            &OptionsDialog::markDirty);
    connect(m_usenetHealthMinSpin, &QSpinBox::valueChanged, this,
            &OptionsDialog::markDirty);
    // A threshold means nothing with no check behind it, and greying it says so
    // rather than leaving a control that silently does nothing.
    connect(m_usenetHealthCombo, &QComboBox::currentIndexChanged, this,
            [this](int index) { m_usenetHealthMinSpin->setEnabled(index > 0); });

    connect(m_usenetAddBtn, &QPushButton::clicked, this, &OptionsDialog::addNewsServer);
    connect(m_usenetRemoveBtn, &QPushButton::clicked, this, &OptionsDialog::removeNewsServer);
    connect(m_usenetTestBtn, &QPushButton::clicked, this, &OptionsDialog::testNewsServer);

    connect(m_usenetServerTable, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem* current, QTreeWidgetItem*) {
                // Commit the row being left before showing the next one, or
                // every edit is lost the moment the selection moves.
                applyNewsServerDetails();
                populateNewsServerDetails(current ? m_usenetServerTable->indexOfTopLevelItem(current)
                                                  : -1);
            });

    // Every detail widget writes straight back into the working copy, so there
    // is no separate "Apply" step to forget. Only the edited row is repainted: a
    // full rebuild would churn every item on each keystroke and re-enter the
    // clear()+restore path that once swallowed addNewsServer()'s selection.
    const auto commit = [this] {
        applyNewsServerDetails();
        updateNewsServerRow(m_currentNewsServer);
        markDirty();
    };
    connect(m_usenetNameEdit, &QLineEdit::editingFinished, this, commit);
    connect(m_usenetHostEdit, &QLineEdit::editingFinished, this, commit);
    connect(m_usenetUserEdit, &QLineEdit::editingFinished, this, commit);
    connect(m_usenetPassEdit, &QLineEdit::editingFinished, this, commit);
    connect(m_usenetHostEdit, &QLineEdit::textChanged, this, &OptionsDialog::updateNewsServerPasswordHint);
    connect(m_usenetUserEdit, &QLineEdit::textChanged, this, &OptionsDialog::updateNewsServerPasswordHint);
    connect(m_usenetPortSpin, &QSpinBox::valueChanged, this, &OptionsDialog::updateNewsServerPasswordHint);
    connect(m_usenetTlsCombo, &QComboBox::currentIndexChanged, this, &OptionsDialog::updateNewsServerPasswordHint);
    connect(m_usenetPortSpin, &QSpinBox::valueChanged, this, commit);
    connect(m_usenetConnSpin, &QSpinBox::valueChanged, this, commit);
    connect(m_usenetLevelSpin, &QSpinBox::valueChanged, this, commit);
    connect(m_usenetRetentionSpin, &QSpinBox::valueChanged, this, commit);
    connect(m_usenetGroupSpin, &QSpinBox::valueChanged, this, commit);
    connect(m_usenetTlsCombo, &QComboBox::currentIndexChanged, this, [this, commit](int index) {
        // Move the port with the encryption mode, but only while it still holds
        // the default for the previous mode — never stomp a port the user typed.
        const int port = m_usenetPortSpin->value();
        if (index == int(NntpTlsMode::Implicit) && port == kDefaultNntpPort)
            m_usenetPortSpin->setValue(kDefaultNntpTlsPort);
        else if (index != int(NntpTlsMode::Implicit) && port == kDefaultNntpTlsPort)
            m_usenetPortSpin->setValue(kDefaultNntpPort);
        commit();
    });
    connect(m_usenetCertCombo, &QComboBox::currentIndexChanged, this, commit);
    connect(m_usenetEntryEnabledCheck, &QCheckBox::toggled, this, commit);
    connect(m_usenetOptionalCheck, &QCheckBox::toggled, this, commit);
    connect(m_usenetJoinGroupCheck, &QCheckBox::toggled, this, commit);
    connect(m_usenetQuotaSpin, &QDoubleSpinBox::valueChanged, this, commit);
    connect(m_usenetQuotaDaySpin, &QSpinBox::valueChanged, this, commit);
    connect(m_usenetQuotaFallThroughCheck, &QCheckBox::toggled, this, commit);
    connect(m_usenetQuotaKindCombo, &QComboBox::currentIndexChanged, this,
            [this, commit] {
        commit();
        updateUsenetEnabledStates();   // the size and day fields follow the kind
    });
    connect(m_usenetUsageEditBtn, &QPushButton::clicked,
            this, &OptionsDialog::onCorrectNewsServerUsage);

    // Initial state: nothing selected yet, so the Account box starts greyed.
    updateUsenetEnabledStates();

    return page;
}

void OptionsDialog::updateUsenetEnabledStates()
{
    // Row selection is the only gate. The "Enable Usenet downloads" switch drives
    // auto-start and deliberately greys nothing, so a provider can be set up before
    // the engine is turned on.
    const bool anySelected = m_currentNewsServer >= 0;
    const std::initializer_list<QWidget*> detailWidgets{
        m_usenetNameEdit, m_usenetHostEdit, m_usenetUserEdit, m_usenetPassEdit,
        m_usenetPortSpin, m_usenetConnSpin, m_usenetLevelSpin,
        m_usenetRetentionSpin, m_usenetGroupSpin, m_usenetTlsCombo, m_usenetCertCombo,
        m_usenetEntryEnabledCheck, m_usenetOptionalCheck,
        m_usenetJoinGroupCheck, m_usenetQuotaKindCombo, m_usenetTestBtn,
        m_usenetRemoveBtn};
    for (QWidget* w : detailWidgets) {
        if (w)
            w->setEnabled(anySelected);
    }

    // The allowance fields follow the kind, the way "Unpack while downloading"
    // follows "Unpack archives": a size on an unmetered account and a billing
    // day on a prepaid block are both meaningless.
    const int kind = m_usenetQuotaKindCombo ? m_usenetQuotaKindCombo->currentIndex() : 0;
    if (m_usenetQuotaSpin)
        m_usenetQuotaSpin->setEnabled(anySelected && kind != int(NntpQuotaKind::None));
    if (m_usenetQuotaDaySpin)
        m_usenetQuotaDaySpin->setEnabled(anySelected && kind == int(NntpQuotaKind::Monthly));
    if (m_usenetQuotaFallThroughCheck)
        m_usenetQuotaFallThroughCheck->setEnabled(anySelected
                                                  && kind != int(NntpQuotaKind::None));
    // Nothing to correct until the daemon has told us what it has measured.
    if (m_usenetUsageEditBtn) {
        const bool known = anySelected && m_currentNewsServer < m_newsServers.size()
            && m_newsServers.at(m_currentNewsServer).contains(QStringLiteral("periodBytes"));
        m_usenetUsageEditBtn->setEnabled(known);
    }
}

void OptionsDialog::loadNewsServers()
{
    if (!m_ipc)
        return;

    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetNewsServers),
                       [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid() || !resp.fieldBool(0))
            return;

        const QScopedValueRollback quiet(m_loading, true);   // rows shown, not edited
        QList<QCborMap> typed;   // before the core's list was there: kept, after it
        if (!m_newsServersLoaded) {
            applyNewsServerDetails();
            typed = m_newsServers;
        }
        m_newsServers.clear();
        const QCborArray rows = resp.fieldArray(1);
        m_newsServers.reserve(int(rows.size()));
        for (const auto& row : rows) {
            if (row.isMap())
                m_newsServers.append(row.toMap());
        }

        m_storedNewsServers = m_newsServers;
        m_newsServers += typed;
        m_currentNewsServer = -1;
        refreshNewsServerTable();
        selectNewsServer(m_newsServers.isEmpty() ? -1 : 0);
        m_newsServersLoaded = true;
        if (typed.isEmpty())
            m_savedLists.newsServers = coreLists().newsServers;
    });
}

void OptionsDialog::saveNewsServers()
{
    if (!m_ipc || !m_newsServersLoaded)
        return;   // never read: an empty list here would wipe the core's

    applyNewsServerDetails();

    QCborArray rows;
    for (const QCborMap& server : std::as_const(m_newsServers))
        rows.append(server);

    // what the core has once it took them
    QList<QCborMap> saved = m_newsServers;
    for (QCborMap& row : saved) {
        const bool typed = !row.take(QStringLiteral("password")).toString().isEmpty();
        row.insert(QStringLiteral("hasPassword"), typed || storedPasswordState(row) == StoredSecret::Kept);
    }

    Ipc::IpcMessage msg(Ipc::IpcMsgType::SetNewsServers);
    msg.append(rows);
    // OK saves and then destroys the dialog, so this reply usually finds it gone: the
    // box then has no parent, and a dropped connection shows none at all.
    m_ipc->sendRequest(std::move(msg), [self = QPointer<OptionsDialog>(this), saved](const Ipc::IpcMessage& resp) {
        if (self && resp.isValid() && resp.fieldBool(0)) {
            self->m_storedNewsServers = saved;
            for (QCborMap& row : self->m_newsServers)
                if (const QCborMap now = self->storedNewsServer(row); !now.isEmpty())
                    row.insert(QStringLiteral("hasPassword"), now.value(QStringLiteral("hasPassword")));
            self->updateNewsServerPasswordHint();
        }
        if (resp.fieldBool(0) || !resp.isValid())
            return;
        AsyncMessageBox::warning(self, tr("News servers"),
                             resp.fieldString(1).isEmpty()
                                 ? tr("The news server list could not be saved.")
                                 : resp.fieldString(1));
    });
}

void OptionsDialog::refreshNewsServerTable()
{
    if (!m_usenetServerTable)
        return;

    const QSignalBlocker block(m_usenetServerTable);
    const int keep = m_currentNewsServer;
    m_usenetServerTable->clear();

    for (int i = 0; i < m_newsServers.size(); ++i) {
        new QTreeWidgetItem(m_usenetServerTable);
        updateNewsServerRow(i);
    }

    if (keep >= 0 && keep < m_usenetServerTable->topLevelItemCount())
        m_usenetServerTable->setCurrentItem(m_usenetServerTable->topLevelItem(keep));

    lookupNewsServerCountries();
}

void OptionsDialog::updateNewsServerRow(int index)
{
    if (!m_usenetServerTable || index < 0 || index >= m_newsServers.size()
        || index >= m_usenetServerTable->topLevelItemCount())
        return;

    // Row position is the list index: this table never enables sorting, so
    // nothing can reorder rows out from under the working copy.
    QTreeWidgetItem* item = m_usenetServerTable->topLevelItem(index);
    const QCborMap& s = m_newsServers.at(index);
    const QString host = s.value(QStringLiteral("host")).toString();
    const QString name = s.value(QStringLiteral("name")).toString();

    item->setText(0, name.isEmpty() ? host : name);
    item->setText(1, host);
    // Flag of the host's resolved address, looked up by the daemon
    const QString cc = m_newsServerCountries.value(host.trimmed());
    item->setIcon(0, CountryFlags::showFlags() ? CountryFlags::withFlag(QIcon(), cc) : QIcon());
    item->setToolTip(0, CountryFlags::tooltip(cc));
    item->setToolTip(1, CountryFlags::tooltip(cc));
    if (!host.trimmed().isEmpty() && !m_newsServerCountries.contains(host.trimmed()))
        QMetaObject::invokeMethod(this, &OptionsDialog::lookupNewsServerCountries,
                                  Qt::QueuedConnection);
    item->setText(2, QString::number(s.value(QStringLiteral("port")).toInteger(kDefaultNntpTlsPort)));
    item->setText(3, QString::number(s.value(QStringLiteral("level")).toInteger(0)));
    item->setText(4, QString::number(s.value(QStringLiteral("maxConnections"))
                                     .toInteger(kDefaultMaxConnections)));
    const qint64 used = s.value(QStringLiteral("periodBytes")).toInteger(0);
    item->setText(5, used > 0 ? formatQuotaGb(used) : QString{});

    // Disabled accounts stay visible but read as inactive, the way a disabled
    // schedule entry does. Re-enabling clears the role instead of painting a
    // "normal" brush -- an explicit one would override the palette and survive a
    // theme change, and rows are now reused rather than rebuilt.
    const bool on = s.value(QStringLiteral("enabled")).toBool(true);
    for (int c = 0; c < m_usenetServerTable->columnCount(); ++c) {
        if (on)
            item->setData(c, Qt::ForegroundRole, QVariant());
        else
            item->setForeground(c, palette().brush(QPalette::Disabled, QPalette::Text));
    }
}

void OptionsDialog::selectNewsServer(int index)
{
    // Never relies on currentItemChanged firing: refreshNewsServerTable() blocks the
    // table's signals, and setCurrentItem() is a no-op when the row is already
    // current -- either one silently skips the detail pane's update.
    if (index < 0 || index >= m_usenetServerTable->topLevelItemCount())
        index = -1;
    {
        const QSignalBlocker block(m_usenetServerTable);
        m_usenetServerTable->setCurrentItem(
            index >= 0 ? m_usenetServerTable->topLevelItem(index) : nullptr);
    }
    populateNewsServerDetails(index);
}

void OptionsDialog::populateNewsServerDetails(int index)
{
    m_currentNewsServer = (index >= 0 && index < m_newsServers.size()) ? index : -1;
    updateUsenetEnabledStates();
    if (m_usenetTestResult) {
        m_usenetTestResult->clear();
        m_usenetTestResult->setStyleSheet(QString{});
    }

    if (m_currentNewsServer < 0) {
        const QSignalBlocker b1(m_usenetNameEdit), b2(m_usenetHostEdit),
            b3(m_usenetUserEdit), b4(m_usenetPassEdit);
        m_usenetNameEdit->clear();
        m_usenetHostEdit->clear();
        m_usenetUserEdit->clear();
        m_usenetPassEdit->clear();
        m_usenetPassEdit->setPlaceholderText(QString{});
        return;
    }

    const QCborMap& s = m_newsServers.at(m_currentNewsServer);

    const QSignalBlocker b1(m_usenetNameEdit), b2(m_usenetHostEdit), b3(m_usenetPortSpin),
        b4(m_usenetTlsCombo), b5(m_usenetUserEdit), b6(m_usenetPassEdit),
        b7(m_usenetConnSpin), b8(m_usenetLevelSpin), b9(m_usenetRetentionSpin),
        bg(m_usenetGroupSpin),
        b10(m_usenetCertCombo), b11(m_usenetEntryEnabledCheck), b12(m_usenetOptionalCheck),
        b13(m_usenetJoinGroupCheck), bq1(m_usenetQuotaKindCombo), bq2(m_usenetQuotaSpin),
        bq3(m_usenetQuotaDaySpin), bq4(m_usenetQuotaFallThroughCheck);

    m_usenetNameEdit->setText(s.value(QStringLiteral("name")).toString());
    m_usenetHostEdit->setText(s.value(QStringLiteral("host")).toString());
    m_usenetPortSpin->setValue(int(s.value(QStringLiteral("port")).toInteger(kDefaultNntpTlsPort)));
    m_usenetTlsCombo->setCurrentIndex(
        int(s.value(QStringLiteral("tls")).toInteger(int(NntpTlsMode::Implicit))));
    m_usenetUserEdit->setText(s.value(QStringLiteral("user")).toString());
    m_usenetConnSpin->setValue(
        int(s.value(QStringLiteral("maxConnections")).toInteger(kDefaultMaxConnections)));
    m_usenetLevelSpin->setValue(int(s.value(QStringLiteral("level")).toInteger(0)));
    m_usenetRetentionSpin->setValue(int(s.value(QStringLiteral("retention")).toInteger(0)));
    m_usenetGroupSpin->setValue(int(s.value(QStringLiteral("group")).toInteger(0)));
    m_usenetCertCombo->setCurrentIndex(
        int(s.value(QStringLiteral("certVerification"))
                .toInteger(int(NntpCertVerification::Strict))));
    m_usenetEntryEnabledCheck->setChecked(s.value(QStringLiteral("enabled")).toBool(true));
    m_usenetOptionalCheck->setChecked(s.value(QStringLiteral("optional")).toBool(false));
    m_usenetJoinGroupCheck->setChecked(s.value(QStringLiteral("joinGroup")).toBool(false));
    m_usenetQuotaKindCombo->setCurrentIndex(
        int(s.value(QStringLiteral("quotaKind")).toInteger(int(NntpQuotaKind::None))));
    m_usenetQuotaSpin->setValue(
        double(s.value(QStringLiteral("quotaBytes")).toInteger(0)) / 1e9);
    m_usenetQuotaDaySpin->setValue(int(s.value(QStringLiteral("quotaResetDay")).toInteger(1)));
    m_usenetQuotaFallThroughCheck->setChecked(
        s.value(QStringLiteral("quotaFallThrough")).toBool(false));
    updateNewsServerUsageLabel();

    // The daemon sends `hasPassword`, never the password. Show that a secret is
    // stored without pretending to display it: typing here replaces it, leaving
    // it alone keeps it.
    m_usenetPassEdit->setText(s.value(QStringLiteral("password")).toString());
    updateNewsServerPasswordHint();

    // Again, now that the combo holds *this* row's kind. The call at the top of
    // this function ran against the previous row's, and the fill above is under
    // a QSignalBlocker, so currentIndexChanged never fired to correct it — which
    // left the allowance fields greyed on a metered account.
    updateUsenetEnabledStates();
}

void OptionsDialog::applyNewsServerDetails()
{
    if (m_currentNewsServer < 0 || m_currentNewsServer >= m_newsServers.size())
        return;

    QCborMap s = m_newsServers.at(m_currentNewsServer);
    s.insert(QStringLiteral("name"), m_usenetNameEdit->text().trimmed());
    s.insert(QStringLiteral("host"), m_usenetHostEdit->text().trimmed());
    s.insert(QStringLiteral("port"), m_usenetPortSpin->value());
    s.insert(QStringLiteral("tls"), m_usenetTlsCombo->currentIndex());
    s.insert(QStringLiteral("user"), m_usenetUserEdit->text());
    s.insert(QStringLiteral("maxConnections"), m_usenetConnSpin->value());
    s.insert(QStringLiteral("level"), m_usenetLevelSpin->value());
    s.insert(QStringLiteral("retention"), m_usenetRetentionSpin->value());
    s.insert(QStringLiteral("group"), m_usenetGroupSpin->value());
    s.insert(QStringLiteral("certVerification"), m_usenetCertCombo->currentIndex());
    s.insert(QStringLiteral("enabled"), m_usenetEntryEnabledCheck->isChecked());
    s.insert(QStringLiteral("optional"), m_usenetOptionalCheck->isChecked());
    s.insert(QStringLiteral("joinGroup"), m_usenetJoinGroupCheck->isChecked());
    s.insert(QStringLiteral("quotaKind"), m_usenetQuotaKindCombo->currentIndex());
    // Decimal GB in, bytes out: an invoice says GB, and storing the typed figure
    // would make the unit part of the stored value.
    s.insert(QStringLiteral("quotaBytes"),
             qint64(m_usenetQuotaSpin->value() * 1e9 + 0.5));
    s.insert(QStringLiteral("quotaResetDay"), m_usenetQuotaDaySpin->value());
    s.insert(QStringLiteral("quotaFallThrough"), m_usenetQuotaFallThroughCheck->isChecked());

    // Only attach `password` when the user actually typed one. An absent field
    // means "keep the stored secret" -- which is the only way a GUI that was
    // never given the password can round-trip the list without erasing it.
    const QString typed = m_usenetPassEdit->text();
    if (!typed.isEmpty())
        s.insert(QStringLiteral("password"), typed);
    else
        s.remove(QStringLiteral("password"));

    m_newsServers[m_currentNewsServer] = s;
}

void OptionsDialog::updateNewsServerUsageLabel()
{
    if (!m_usenetUsageLabel)
        return;
    if (m_currentNewsServer < 0 || m_currentNewsServer >= m_newsServers.size()) {
        m_usenetUsageLabel->clear();
        return;
    }

    const QCborMap& s = m_newsServers.at(m_currentNewsServer);
    if (!s.contains(QStringLiteral("periodBytes"))) {
        // The engine is not running, so nothing has been measured to report.
        m_usenetUsageLabel->setText(tr("not measured — the Usenet engine is stopped"));
        return;
    }

    const qint64 used = s.value(QStringLiteral("periodBytes")).toInteger(0);
    const qint64 allowance = s.value(QStringLiteral("quotaBytes")).toInteger(0);
    const int kind = int(s.value(QStringLiteral("quotaKind")).toInteger(0));
    const QString resets = s.value(QStringLiteral("resetsOn")).toString();

    QString text;
    if (kind == int(NntpQuotaKind::None) || allowance <= 0)
        text = tr("%1 used").arg(formatQuotaGb(used));
    else
        text = tr("%1 of %2").arg(formatQuotaGb(used), formatQuotaGb(allowance));

    if (kind == int(NntpQuotaKind::Monthly) && !resets.isEmpty()) {
        // Short and local: the row is one line, and the daemon's ISO date is for
        // the wire, not for reading.
        const QDate when = QDate::fromString(resets, Qt::ISODate);
        text += tr(", resets %1").arg(when.isValid()
                                          ? toDisplayString(when)
                                          : resets);
    }
    if (s.value(QStringLiteral("overQuota")).toBool(false))
        text += tr(" — spent");

    // Say whose number it is. Ours is the application-level inbound byte count,
    // so it reads a few percent under the provider's and a user comparing the
    // two would otherwise file it as a bug.
    m_usenetUsageLabel->setText(text);
    m_usenetUsageLabel->setToolTip(
        tr("Measured here, not reported by the provider — NNTP has no command "
           "that asks. Expect a few percent below your provider's own figure."));
}

void OptionsDialog::onCorrectNewsServerUsage()
{
    if (!m_ipc || m_currentNewsServer < 0 || m_currentNewsServer >= m_newsServers.size())
        return;

    const QCborMap& s = m_newsServers.at(m_currentNewsServer);
    const QString accountId = s.value(QStringLiteral("accountId")).toString();
    if (accountId.isEmpty())
        return;

    // Typing in the provider's own figure is strictly more useful than a reset
    // button, and it is the only recourse when a plan changes mid-period or a
    // block account is topped up. 0 is the reset.
    bool ok = false;
    const double current = double(s.value(QStringLiteral("periodBytes")).toInteger(0)) / 1e9;
    const double value = QInputDialog::getDouble(
        this, tr("Correct usage"),
        tr("Used this period, in GB.\n\nEnter what your provider's control panel "
           "says, or 0 to start again."),
        current, 0.0, 1000000.0, 1, &ok);
    if (!ok)
        return;

    Ipc::IpcMessage msg(Ipc::IpcMsgType::SetNewsServerUsage);
    msg.append(accountId);
    msg.append(qint64(value * 1e9 + 0.5));
    msg.append(qint64(-1));   // leave the all-time figure alone
    m_ipc->sendRequest(std::move(msg), [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            AsyncMessageBox::warning(this, tr("News servers"),
                                 resp.fieldString(1).isEmpty()
                                     ? tr("The usage counter could not be changed.")
                                     : resp.fieldString(1));
            return;
        }
        // Re-read rather than patch the working copy: the daemon may have rolled
        // the period over in the same breath.
        loadNewsServers();
    });
}

void OptionsDialog::addNewsServer()
{
    if (m_newsServers.size() >= Preferences::kMaxUsenetServers) {
        QMessageBox::information(this, tr("News servers"),
                                 tr("At most %1 news servers can be configured.")
                                     .arg(Preferences::kMaxUsenetServers));
        return;
    }

    applyNewsServerDetails();

    QCborMap fresh;
    fresh.insert(QStringLiteral("name"), tr("New server"));
    fresh.insert(QStringLiteral("host"), QString{});
    fresh.insert(QStringLiteral("port"), int(kDefaultNntpTlsPort));
    fresh.insert(QStringLiteral("tls"), int(NntpTlsMode::Implicit));
    fresh.insert(QStringLiteral("maxConnections"), kDefaultMaxConnections);
    fresh.insert(QStringLiteral("level"), 0);
    fresh.insert(QStringLiteral("certVerification"), int(NntpCertVerification::Strict));
    fresh.insert(QStringLiteral("enabled"), true);
    m_newsServers.append(fresh);

    // Leave m_currentNewsServer alone until the row exists: setting it first makes
    // refreshNewsServerTable() restore the new row under its own signal blocker, and
    // the select below then has nothing left to change.
    refreshNewsServerTable();
    selectNewsServer(int(m_newsServers.size()) - 1);
    m_usenetHostEdit->setFocus();
    markDirty();
}

void OptionsDialog::removeNewsServer()
{
    if (m_currentNewsServer < 0 || m_currentNewsServer >= m_newsServers.size())
        return;

    m_newsServers.removeAt(m_currentNewsServer);
    m_currentNewsServer = -1;
    refreshNewsServerTable();
    selectNewsServer(m_usenetServerTable->topLevelItemCount() > 0 ? 0 : -1);
    markDirty();
}

void OptionsDialog::testNewsServer()
{
    if (!m_ipc || m_currentNewsServer < 0)
        return;

    applyNewsServerDetails();
    const QCborMap server = m_newsServers.at(m_currentNewsServer);
    if (server.value(QStringLiteral("host")).toString().trimmed().isEmpty()) {
        m_usenetTestResult->setText(tr("Enter a host name first."));
        return;
    }

    m_usenetTestBtn->setEnabled(false);
    m_usenetTestResult->setText(tr("Connecting…"));
    m_usenetTestResult->setStyleSheet(QString{});

    Ipc::IpcMessage msg(Ipc::IpcMsgType::TestNewsServer);
    msg.append(server);
    m_ipc->sendRequest(std::move(msg), [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        m_usenetTestBtn->setEnabled(m_currentNewsServer >= 0);
        if (!resp.isValid()) {
            m_usenetTestResult->clear();   // connection dropped: no verdict either way
            return;
        }
        if (!resp.fieldBool(0)) {
            m_usenetTestResult->setText(resp.fieldString(1));
            m_usenetTestResult->setStyleSheet(QStringLiteral("color: %1;").arg(roleColorName(TextRole::Error)));
            revealTestResult(m_usenetTestResult);
            return;
        }
        const QCborArray result = resp.fieldArray(1);
        const bool ok = result.at(0).toBool(false);
        // The provider's own status line, verbatim: "481 Authentication failed"
        // tells the user which half of the form to fix; "connection failed"
        // does not.
        m_usenetTestResult->setText(result.at(1).toString());
        m_usenetTestResult->setStyleSheet(
            ok ? QStringLiteral("color: %1;").arg(roleColorName(TextRole::Good)) : QStringLiteral("color: %1;").arg(roleColorName(TextRole::Error)));
        revealTestResult(m_usenetTestResult);
    });
}

// ---------------------------------------------------------------------------
// Indexers page — the shared newznab / torznab search accounts
//
// Its own page rather than a second list on the Usenet page, because the client
// is shared: newznab and torznab are the same API, Prowlarr and NZBHydra2 serve
// both from one endpoint, and a BitTorrent module would configure its indexers
// right here.
//
// Deliberately the same eight-function shape as the news-server list above. Both
// solve the problem of editing a list whose secrets the GUI is never given, and
// two answers to that would be one too many.
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createIndexersRssPage()
{
    auto* page = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(page);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    m_indexerTabs = new QTabWidget(page);
    pageLayout->addWidget(m_indexerTabs, 1);
    const auto addTab = [this](QWidget* body, const QString& title) {
        DialogSizing::enableHeightForWidth(body);
        auto* area = new ContentScrollArea(m_indexerTabs);
        area->setWidget(body);
        m_indexerTabs->addTab(area, title);
    };
    addTab(createIndexersPage(), tr("Indexers"));
    addTab(createFeedsPage(), tr("RSS feeds"));
    return page;
}

QWidget* OptionsDialog::createIndexersPage()
{
    auto* page = new QWidget(this);
    auto* mainLayout = new QVBoxLayout(page);
    mainLayout->setContentsMargins(4, 4, 4, 4);

    auto* intro = new QLabel(
        tr("Search indexers answer keyword searches and hand back an NZB or a torrent. "
           "They are separate from your news servers: on Usenet the provider you "
           "download from and the service you search are different businesses."), page);
    intro->setWordWrap(true);
    mainLayout->addWidget(intro);

    // -- Account list -------------------------------------------------------
    auto* listGroup = new QGroupBox(tr("Indexers"), page);
    auto* listLayout = new QVBoxLayout(listGroup);

    auto* table = new ListTreeWidget(listGroup);
    m_indexerTable = table;
    m_indexerTable->setHeaderLabels({tr("Name"), tr("URL"), tr("Type"), tr("API key")});
    m_indexerTable->setRootIsDecorated(false);
    m_indexerTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_indexerTable->setColumnCount(4);
    m_indexerTable->header()->setStretchLastSection(true);
    table->bindColumns(QStringLiteral("optionsIndexers"), {130, 240, 80, 70});
    giveListRoom(m_indexerTable, 5, ListGrowth::Capped);
    listLayout->addWidget(m_indexerTable);

    auto* btnRow = new QHBoxLayout;
    btnRow->addStretch();
    m_indexerAddBtn = new QPushButton(tr("Add"), listGroup);
    m_indexerRemoveBtn = new QPushButton(tr("Remove"), listGroup);
    btnRow->addWidget(m_indexerAddBtn);
    btnRow->addWidget(m_indexerRemoveBtn);
    listLayout->addLayout(btnRow);
    mainLayout->addWidget(listGroup);

    // -- Details ------------------------------------------------------------
    auto* details = new QGroupBox(tr("Indexer"), page);
    auto* form = new QFormLayout(details);
    // See createUsenetPage(): the same two settings are what let the test result
    // label use the group's full width and grow a line when it wraps.
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    DialogSizing::enableHeightForWidth(details);

    m_indexerEntryEnabledCheck = new QCheckBox(tr("Enabled"), details);
    form->addRow(m_indexerEntryEnabledCheck);

    m_indexerNameEdit = new QLineEdit(details);
    m_indexerNameEdit->setPlaceholderText(tr("Display name"));
    m_indexerNameEdit->setToolTip(
        tr("Also the identity of this account: it names the cached capabilities "
           "and appears in the Indexer column of the results."));
    form->addRow(tr("Name:"), m_indexerNameEdit);

    m_indexerUrlEdit = new QLineEdit(details);
    m_indexerUrlEdit->setObjectName(QStringLiteral("indexerUrl"));
    m_indexerUrlEdit->setPlaceholderText(QStringLiteral("https://api.example.org/"));
    m_indexerUrlEdit->setToolTip(
        tr("The API base URL. A bare host gets \"/api\" added; a URL that already "
           "has a path is used exactly as typed, which is what Jackett and "
           "NZBHydra2 endpoints need."));
    form->addRow(tr("API URL:"), m_indexerUrlEdit);

    m_indexerApiKeyEdit = new QLineEdit(details);
    m_indexerApiKeyEdit->setObjectName(QStringLiteral("indexerKey"));
    m_indexerApiKeyEdit->setEchoMode(QLineEdit::Password);
    form->addRow(tr("API key:"), m_indexerApiKeyEdit);

    m_indexerKindCombo = new QComboBox(details);
    // Order matches IndexerKind, so currentIndex() is the enum value.
    m_indexerKindCombo->addItem(tr("Newznab (Usenet)"));
    m_indexerKindCombo->addItem(tr("Torznab (BitTorrent)"));
    m_indexerKindCombo->addItem(tr("Both — Prowlarr, NZBHydra2"));
    form->addRow(tr("Type:"), m_indexerKindCombo);

    addTestRow(form, details, m_indexerTestBtn, m_indexerTestResult);

    mainLayout->addWidget(details);

    // -- Search settings ----------------------------------------------------
    auto* searchGroup = new QGroupBox(tr("Searching"), page);
    auto* searchForm = new QFormLayout(searchGroup);

    m_indexerLimitSpin = new QSpinBox(searchGroup);
    m_indexerLimitSpin->setRange(10, 1000);
    m_indexerLimitSpin->setToolTip(
        tr("Rows to ask for per request. An indexer that allows fewer silently "
           "returns fewer, so this is an upper bound rather than a promise."));
    searchForm->addRow(tr("Results per request:"), m_indexerLimitSpin);

    m_indexerPagesSpin = new QSpinBox(searchGroup);
    m_indexerPagesSpin->setRange(1, 20);
    m_indexerPagesSpin->setToolTip(
        tr("How many pages one search may fetch from each indexer.\n\n"
           "Every page is an API call against the allowance your account has, so "
           "this is a spending limit, not a speed setting."));
    searchForm->addRow(tr("Pages per search:"), m_indexerPagesSpin);

    m_indexerTimeoutSpin = new QSpinBox(searchGroup);
    m_indexerTimeoutSpin->setRange(5, 300);
    m_indexerTimeoutSpin->setSuffix(tr(" s"));
    searchForm->addRow(tr("Request timeout:"), m_indexerTimeoutSpin);

    m_indexerCapsRefreshSpin = new QSpinBox(searchGroup);
    m_indexerCapsRefreshSpin->setRange(1, 365);
    m_indexerCapsRefreshSpin->setSuffix(tr(" days"));
    m_indexerCapsRefreshSpin->setToolTip(
        tr("How often to re-read what each indexer supports. A stale answer never "
           "blocks a search — it only means a query field stays greyed out that "
           "the indexer has since started accepting."));
    searchForm->addRow(tr("Refresh capabilities every:"), m_indexerCapsRefreshSpin);

    m_usenetRetryOtherNzbCheck =
        new QCheckBox(tr("When a Usenet download fails, grab another NZB of it"), searchGroup);
    m_usenetRetryOtherNzbCheck->setToolTip(
        tr("For downloads that came from an indexer search or feed. The indexer's own "
           "replacement is used when it offers one; otherwise the indexers are "
           "searched for the same episode or title, and the newest result of a "
           "similar size not tried yet is queued. Up to three tries."));
    searchForm->addRow(m_usenetRetryOtherNzbCheck);
    connect(m_usenetRetryOtherNzbCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    mainLayout->addWidget(searchGroup);
    mainLayout->addStretch();

    // -- Wiring -------------------------------------------------------------
    connect(m_indexerAddBtn, &QPushButton::clicked, this, &OptionsDialog::addIndexer);
    connect(m_indexerRemoveBtn, &QPushButton::clicked, this, &OptionsDialog::removeIndexer);
    connect(m_indexerTestBtn, &QPushButton::clicked, this, &OptionsDialog::testIndexer);

    for (QSpinBox* box : {m_indexerLimitSpin, m_indexerPagesSpin,
                          m_indexerTimeoutSpin, m_indexerCapsRefreshSpin}) {
        connect(box, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    }

    connect(m_indexerTable, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem* current, QTreeWidgetItem*) {
                // Commit the row being left before showing the next one, or every
                // edit is lost the moment the selection moves.
                applyIndexerDetails();
                populateIndexerDetails(
                    current ? m_indexerTable->indexOfTopLevelItem(current) : -1);
            });

    const auto commit = [this] {
        applyIndexerDetails();
        updateIndexerRow(m_currentIndexer);
        markDirty();
    };
    connect(m_indexerNameEdit, &QLineEdit::editingFinished, this, commit);
    connect(m_indexerUrlEdit, &QLineEdit::editingFinished, this, commit);
    connect(m_indexerApiKeyEdit, &QLineEdit::editingFinished, this, commit);
    connect(m_indexerNameEdit, &QLineEdit::textChanged, this, &OptionsDialog::updateIndexerKeyHint);
    connect(m_indexerUrlEdit, &QLineEdit::textChanged, this, &OptionsDialog::updateIndexerKeyHint);
    connect(m_indexerKindCombo, &QComboBox::currentIndexChanged, this,
            [commit](int) { commit(); });
    connect(m_indexerEntryEnabledCheck, &QCheckBox::toggled, this,
            [commit](bool) { commit(); });

    return page;
}

// ---------------------------------------------------------------------------
// Feeds page — saved searches, polled on a schedule
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createFeedsPage()
{
    auto* page = new QWidget(this);
    auto* mainLayout = new QVBoxLayout(page);
    mainLayout->setContentsMargins(4, 4, 4, 4);

    auto* intro = new QLabel(
        tr("A feed is a search that runs on its own and queues what it finds. Its "
           "first check adds nothing — it only records what the indexer already "
           "lists, because otherwise a new feed would download everything still "
           "on the server."), page);
    intro->setWordWrap(true);
    mainLayout->addWidget(intro);

    // -- Feed list ----------------------------------------------------------
    auto* listGroup = new QGroupBox(tr("Feeds"), page);
    auto* listLayout = new QVBoxLayout(listGroup);

    auto* table = new ListTreeWidget(listGroup);
    m_feedTable = table;
    m_feedTable->setHeaderLabels({tr("Name"), tr("Search"), tr("Every"), tr("Last checked")});
    m_feedTable->setRootIsDecorated(false);
    m_feedTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_feedTable->setColumnCount(4);
    m_feedTable->header()->setStretchLastSection(true);
    table->bindColumns(QStringLiteral("optionsFeeds"), {130, 200, 70, 140});
    giveListRoom(m_feedTable, 5, ListGrowth::Capped);
    listLayout->addWidget(m_feedTable);

    auto* btnRow = new QHBoxLayout;
    btnRow->addStretch();
    m_feedShowBtn = new QPushButton(tr("Show Feed"), listGroup);
    m_feedShowBtn->setToolTip(
        tr("List the releases this feed has found in a search tab. Download any of "
           "them from there."));
    btnRow->addWidget(m_feedShowBtn);
    m_feedAddBtn = new QPushButton(tr("Add"), listGroup);
    m_feedRemoveBtn = new QPushButton(tr("Remove"), listGroup);
    btnRow->addWidget(m_feedAddBtn);
    btnRow->addWidget(m_feedRemoveBtn);
    listLayout->addLayout(btnRow);
    mainLayout->addWidget(listGroup);

    // -- Details ------------------------------------------------------------
    auto* details = new QGroupBox(tr("Feed"), page);
    auto* form = new QFormLayout(details);
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    DialogSizing::enableHeightForWidth(details);

    m_feedEnabledCheck = new QCheckBox(tr("Enabled"), details);
    form->addRow(m_feedEnabledCheck);

    m_feedNameEdit = new QLineEdit(details);
    m_feedNameEdit->setPlaceholderText(tr("Display name"));
    m_feedNameEdit->setToolTip(
        tr("Also the identity of this feed: it names the file that remembers what "
           "the feed has already seen."));
    form->addRow(tr("Name:"), m_feedNameEdit);

    m_feedKindCombo = new QComboBox(details);
    // Order matches IndexerFeedKind, so currentIndex() is the enum value.
    m_feedKindCombo->addItem(tr("Search my indexers"));
    m_feedKindCombo->addItem(tr("An RSS address I paste"));
    form->addRow(tr("Source:"), m_feedKindCombo);

    m_feedQueryEdit = new QLineEdit(details);
    m_feedQueryEdit->setToolTip(
        tr("Keywords. Leave it empty to take everything new in the categories "
           "below."));
    form->addRow(tr("Search for:"), m_feedQueryEdit);

    m_feedCategoriesEdit = new QLineEdit(details);
    m_feedCategoriesEdit->setPlaceholderText(tr("e.g. 2000, 5000"));
    m_feedCategoriesEdit->setToolTip(
        tr("Newznab category numbers, separated by commas. Empty means every "
           "category."));
    form->addRow(tr("Categories:"), m_feedCategoriesEdit);

    m_feedIndexersEdit = new QLineEdit(details);
    m_feedIndexersEdit->setToolTip(
        tr("Which indexers to ask, by name and separated by commas. Empty means "
           "all of them.\n\nAdding one later does not fetch its back catalogue: "
           "a new indexer gets its own first check, which adds nothing."));
    form->addRow(tr("Indexers:"), m_feedIndexersEdit);

    m_feedUrlEdit = new QLineEdit(details);
    m_feedUrlEdit->setPlaceholderText(QStringLiteral("https://indexer.example/rss?..."));
    m_feedUrlEdit->setToolTip(
        tr("The RSS address from your indexer's website. It contains your API "
           "key, so it is stored encrypted and is only ever shown back to you "
           "with the key hidden."));
    form->addRow(tr("Feed URL:"), m_feedUrlEdit);

    m_feedNetworkCombo = new QComboBox(details);
    m_feedNetworkCombo->addItem(tr("Detect per release"), QStringLiteral("auto"));
    m_feedNetworkCombo->addItem(tr("Usenet (NZB)"), QStringLiteral("usenet"));
    m_feedNetworkCombo->addItem(tr("BitTorrent"), QStringLiteral("bittorrent"));
    m_feedNetworkCombo->setToolTip(
        tr("Where this feed's releases are queued. Detection reads magnet links, "
           ".torrent links and the enclosure type; pick BitTorrent for a tracker "
           "feed that gives none of these.\n\nWith Usenet or BitTorrent picked, "
           "ed2k and ed3k links are not read."));
    form->addRow(tr("Network:"), m_feedNetworkCombo);

    m_feedAcceptEdit = new QLineEdit(details);
    m_feedAcceptEdit->setToolTip(
        tr("Only queue releases whose name matches this pattern. Empty accepts "
           "everything."));
    form->addRow(tr("Must match:"), m_feedAcceptEdit);

    m_feedRejectEdit = new QLineEdit(details);
    m_feedRejectEdit->setToolTip(
        tr("Never queue a release whose name matches this pattern. It wins over "
           "the one above."));
    form->addRow(tr("Must not match:"), m_feedRejectEdit);

    m_feedMinSizeSpin = new QSpinBox(details);
    m_feedMinSizeSpin->setRange(0, 1024 * 1024);
    m_feedMinSizeSpin->setSuffix(tr(" MB"));
    m_feedMinSizeSpin->setSpecialValueText(tr("no minimum"));
    form->addRow(tr("Smallest:"), m_feedMinSizeSpin);

    m_feedMaxSizeSpin = new QSpinBox(details);
    m_feedMaxSizeSpin->setRange(0, 1024 * 1024);
    m_feedMaxSizeSpin->setSuffix(tr(" MB"));
    m_feedMaxSizeSpin->setSpecialValueText(tr("no maximum"));
    form->addRow(tr("Largest:"), m_feedMaxSizeSpin);

    m_feedMaxAgeSpin = new QSpinBox(details);
    m_feedMaxAgeSpin->setRange(0, 3650);
    m_feedMaxAgeSpin->setSuffix(tr(" days"));
    m_feedMaxAgeSpin->setSpecialValueText(tr("any age"));
    form->addRow(tr("Posted within:"), m_feedMaxAgeSpin);

    m_feedIntervalSpin = new QSpinBox(details);
    m_feedIntervalSpin->setRange(IndexerFeed::kMinIntervalMinutes, 10080);
    m_feedIntervalSpin->setSuffix(tr(" minutes"));
    m_feedIntervalSpin->setToolTip(
        tr("How often to check. Fifteen minutes is the floor: most indexers ask "
           "for no more than that, and checking harder gets an account "
           "suspended."));
    form->addRow(tr("Check every:"), m_feedIntervalSpin);

    m_feedActionCombo = new QComboBox(details);
    // Order is the value: 1 is listOnly.
    m_feedActionCombo->addItem(tr("Download"));
    m_feedActionCombo->addItem(tr("List only"));
    m_feedActionCombo->setToolTip(
        tr("What happens to new releases that match. \"List only\" downloads nothing "
           "by itself: use Show Feed to look through them.\n\nSwitching back to "
           "Download does not queue what was listed before."));
    form->addRow(tr("New releases:"), m_feedActionCombo);

    m_feedHistorySpin = new QSpinBox(details);
    m_feedHistorySpin->setRange(1, IndexerFeed::kMaxHistory);
    m_feedHistorySpin->setValue(IndexerFeed::kDefaultHistory);
    m_feedHistorySpin->setSuffix(tr(" releases"));
    m_feedHistorySpin->setToolTip(
        tr("How many releases Show Feed keeps for this feed, also after the website "
           "stops listing them. The oldest are dropped first."));
    form->addRow(tr("Keep listed:"), m_feedHistorySpin);

    // The download category everything this feed queues lands in. Named in full
    // in the UI too: "Categories" three rows up is the *indexer's* category ids.
    m_feedDownloadCategoryCombo = new QComboBox(details);
    m_feedDownloadCategoryCombo->addItem(tr("No category"), 0);
    m_feedDownloadCategoryCombo->setToolTip(
        tr("Which download category this feed's matches go into. The category "
           "decides the folder they finish in, and it is resolved when a release "
           "completes — so repointing the category moves what is still running "
           "with it.\n\nTorrents from a torznab indexer go to the BitTorrent "
           "download folder instead."));
    form->addRow(tr("Download category:"), m_feedDownloadCategoryCombo);

    m_feedGrabExistingCheck = new QCheckBox(tr("Queue what it already lists"), details);
    m_feedGrabExistingCheck->setToolTip(
        tr("Normally a feed's first check only takes note of what is there and "
           "queues nothing, because everything an indexer still holds is new to "
           "a feed that has never run. Turn this on to take the back catalogue "
           "as well — it can be a great deal of it."));
    form->addRow(m_feedGrabExistingCheck);

    auto* checkRow = new QHBoxLayout;
    m_feedCheckBtn = new QPushButton(tr("Check now"), details);
    checkRow->addWidget(m_feedCheckBtn);
    m_feedStatusLabel = new QLabel(details);
    m_feedStatusLabel->setWordWrap(true);
    checkRow->addWidget(m_feedStatusLabel, 1);
    form->addRow(QString(), checkRow);

    mainLayout->addWidget(details);

    // -- For every feed -----------------------------------------------------
    auto* common = new QGroupBox(tr("All feeds"), page);
    auto* commonLayout = new QVBoxLayout(common);
    m_feedFileLinksCheck = new QCheckBox(tr("Read ed2k and ed3k links"), common);
    m_feedFileLinksCheck->setToolTip(
        tr("An RSS address can also list ed2k and ed3k file links, as the link of an "
           "entry or in its text. They are queued like the feed's other releases. "
           "Entries with an NZB or a torrent keep using that."));
    commonLayout->addWidget(m_feedFileLinksCheck);
    m_feedEnhanceCheck = new QCheckBox(tr("Enhance feed data for Sonarr and Radarr"), common);
    m_feedEnhanceCheck->setToolTip(
        tr("Helps Sonarr and Radarr recognise eD2K files: adds the IMDb id when the name "
           "clearly fits, offers a file's other names as releases of their own, and moves "
           "the year of a movie next to its title. The Integrations page then also shows "
           "what is being searched."));
    commonLayout->addWidget(m_feedEnhanceCheck);
    mainLayout->addWidget(common);
    mainLayout->addStretch();

    for (QCheckBox* check : {m_feedFileLinksCheck, m_feedEnhanceCheck})
        connect(check, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_feedTable, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem* current, QTreeWidgetItem*) {
        applyFeedDetails();
        selectFeed(current ? m_feedTable->indexOfTopLevelItem(current) : -1);
    });
    connect(m_feedAddBtn, &QPushButton::clicked, this, &OptionsDialog::addFeed);
    connect(m_feedRemoveBtn, &QPushButton::clicked, this, &OptionsDialog::removeFeed);
    connect(m_feedCheckBtn, &QPushButton::clicked, this, &OptionsDialog::checkFeedNow);
    connect(m_feedShowBtn, &QPushButton::clicked, this, &OptionsDialog::showFeed);
    m_feedTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_feedTable, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        if (!m_feedTable->itemAt(pos))
            return;
        QMenu menu(this);
        menu.addAction(tr("Show Feed"), this, &OptionsDialog::showFeed);
        menu.addAction(tr("Check now"), this, &OptionsDialog::checkFeedNow);
        menu.exec(m_feedTable->viewport()->mapToGlobal(pos));
    });
    connect(m_feedActionCombo, &QComboBox::currentIndexChanged, this, [this] {
        updateFeedModeControls();
        markDirty();
    });

    connect(m_feedKindCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        // A URL feed carries its own query; a saved search builds one.
        const bool have = m_currentFeed >= 0 && m_currentFeed < m_feeds.size();
        const bool isUrl = index == 1;
        m_feedUrlEdit->setEnabled(have && isUrl);
        m_feedNetworkCombo->setEnabled(have && isUrl);
        m_feedQueryEdit->setEnabled(have && !isUrl);
        m_feedCategoriesEdit->setEnabled(have && !isUrl);
        m_feedIndexersEdit->setEnabled(have && !isUrl);
        markDirty();
    });

    for (QLineEdit* edit : {m_feedNameEdit, m_feedQueryEdit, m_feedCategoriesEdit,
                            m_feedIndexersEdit, m_feedUrlEdit, m_feedAcceptEdit,
                            m_feedRejectEdit}) {
        connect(edit, &QLineEdit::textEdited, this, &OptionsDialog::markDirty);
    }
    for (QSpinBox* spin : {m_feedMinSizeSpin, m_feedMaxSizeSpin, m_feedMaxAgeSpin,
                           m_feedIntervalSpin, m_feedHistorySpin}) {
        connect(spin, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    }
    for (QCheckBox* check : {m_feedEnabledCheck, m_feedGrabExistingCheck})
        connect(check, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_feedDownloadCategoryCombo, &QComboBox::currentIndexChanged, this,
            &OptionsDialog::markDirty);
    connect(m_feedNetworkCombo, &QComboBox::currentIndexChanged, this,
            &OptionsDialog::markDirty);

    loadDownloadCategories();

    // Start in the nothing-selected state. loadFeeds() only reaches selectFeed()
    // once the daemon answers, and until then an enabled-looking form invites
    // typing into fields that belong to no feed.
    selectFeed(-1);

    return page;
}

void OptionsDialog::loadIndexers()
{
    if (!m_ipc)
        return;

    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetIndexers),
                       [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid() || !resp.fieldBool(0))
            return;

        const QScopedValueRollback quiet(m_loading, true);   // rows shown, not edited
        QList<QCborMap> typed;   // before the core's list was there: kept, after it
        if (!m_indexersLoaded) {
            applyIndexerDetails();
            typed = m_indexers;
        }
        m_indexers.clear();
        const QCborArray rows = resp.fieldArray(1);
        m_indexers.reserve(int(rows.size()));
        for (const auto& row : rows) {
            if (row.isMap())
                m_indexers.append(row.toMap());
        }

        m_storedIndexers = m_indexers;
        m_indexers += typed;
        m_currentIndexer = -1;
        refreshIndexerTable();
        selectIndexer(m_indexers.isEmpty() ? -1 : 0);
        m_indexersLoaded = true;
        if (typed.isEmpty())
            m_savedLists.indexers = coreLists().indexers;
    });
}

void OptionsDialog::saveIndexers()
{
    if (!m_ipc || !m_indexersLoaded)
        return;   // never read: an empty list here would wipe the core's

    applyIndexerDetails();

    QCborArray rows;
    for (const QCborMap& indexer : std::as_const(m_indexers))
        rows.append(indexer);

    // what the core has once it took them
    QList<QCborMap> saved = m_indexers;
    for (QCborMap& row : saved) {
        const bool typed = !row.take(QStringLiteral("apiKey")).toString().isEmpty();
        row.insert(QStringLiteral("hasApiKey"), typed || storedKeyState(row) == StoredSecret::Kept);
    }

    Ipc::IpcMessage msg(Ipc::IpcMsgType::SetIndexers);
    msg.append(rows);
    // Same as saveNewsServers(): the dialog is usually gone by the reply.
    m_ipc->sendRequest(std::move(msg), [self = QPointer<OptionsDialog>(this), saved](const Ipc::IpcMessage& resp) {
        if (self && resp.isValid() && resp.fieldBool(0)) {
            self->m_storedIndexers = saved;
            for (QCborMap& row : self->m_indexers)
                if (const QCborMap now = self->storedIndexer(row); !now.isEmpty())
                    row.insert(QStringLiteral("hasApiKey"), now.value(QStringLiteral("hasApiKey")));
            for (int i = 0; i < self->m_indexers.size(); ++i)
                self->updateIndexerRow(i);
            self->updateIndexerKeyHint();
        }
        if (resp.fieldBool(0) || !resp.isValid())
            return;
        AsyncMessageBox::warning(self, tr("Indexers"),
                             resp.fieldString(1).isEmpty()
                                 ? tr("The indexer list could not be saved.")
                                 : resp.fieldString(1));
    });
}

void OptionsDialog::loadDownloadCategories()
{
    if (!m_ipc || !m_feedDownloadCategoryCombo)
        return;

    m_ipc->sendRequest(
        Ipc::IpcMessage(Ipc::IpcMsgType::GetCategories),
        [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
            if (!self || !m_feedDownloadCategoryCombo || !resp.fieldBool(0))
                return;

            // Remember the selection by category index, not by row: the list can
            // have been re-ordered between the two.
            const int previous = m_feedDownloadCategoryCombo->currentData().toInt();

            const QSignalBlocker blocker(m_feedDownloadCategoryCombo);
            m_feedDownloadCategoryCombo->clear();
            m_feedDownloadCategoryCombo->addItem(tr("No category"), 0);

            QStringList titles;
            for (const auto& value : resp.fieldArray(1))
                titles << value.toMap().value(QStringLiteral("title")).toString();
            titles = uniqueCategoryTitles(titles);
            // Index 0 is the implicit "All", which is not a category a feed
            // files into — it is the absence of one, already offered above.
            for (int i = 1; i < titles.size(); ++i)
                m_feedDownloadCategoryCombo->addItem(titles.at(i), i);

            const int row = m_feedDownloadCategoryCombo->findData(previous);
            m_feedDownloadCategoryCombo->setCurrentIndex(row >= 0 ? row : 0);
        });
}

void OptionsDialog::loadFeeds()
{
    if (!m_ipc)
        return;

    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetIndexerFeeds),
                       [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid() || !resp.fieldBool(0))
            return;

        const QScopedValueRollback quiet(m_loading, true);   // rows shown, not edited
        QList<QCborMap> typed;   // before the core's list was there: kept, after it
        if (!m_feedsLoaded) {
            applyFeedDetails();
            typed = m_feeds;
        }
        m_feeds.clear();
        const QCborArray rows = resp.fieldArray(1);
        m_feeds.reserve(int(rows.size()));
        for (const auto& row : rows) {
            if (!row.isMap())
                continue;
            QCborMap feed = row.toMap();
            // The URL arrives redacted, and `url` doubles as "the new one the
            // user typed". Keep the redacted text under its own key so the field
            // can show it without applyFeedDetails() mistaking it for an edit —
            // and so an untouched feed does not appear to lose its address.
            feed.insert(QStringLiteral("displayUrl"), feed.value(QStringLiteral("url")));
            feed.remove(QStringLiteral("url"));
            m_feeds.append(feed);
        }
        m_feeds += typed;

        m_currentFeed = -1;
        refreshFeedTable();
        selectFeed(m_feeds.isEmpty() ? -1 : 0);
        m_feedsLoaded = true;
        if (typed.isEmpty())
            m_savedLists.feeds = coreLists().feeds;
    });
}

void OptionsDialog::saveFeeds()
{
    if (!m_ipc || !m_feedsLoaded)
        return;   // never read: an empty list here would wipe the core's

    applyFeedDetails();

    QCborArray rows;
    for (const QCborMap& feed : std::as_const(m_feeds)) {
        QCborMap row = feed;
        row.remove(QStringLiteral("displayUrl"));   // ours, not the wire's
        rows.append(row);
    }

    Ipc::IpcMessage msg(Ipc::IpcMsgType::SetIndexerFeeds);
    msg.append(rows);
    // Same as saveNewsServers(): the dialog is usually gone by the reply.
    m_ipc->sendRequest(std::move(msg), [self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (resp.fieldBool(0) || !resp.isValid())
            return;
        AsyncMessageBox::warning(self, tr("Feeds"),
                             resp.fieldString(1).isEmpty()
                                 ? tr("The feed list could not be saved.")
                                 : resp.fieldString(1));
    });
}

void OptionsDialog::refreshFeedTable()
{
    if (!m_feedTable)
        return;

    const QSignalBlocker block(m_feedTable);
    const int keep = m_currentFeed;
    m_feedTable->clear();

    for (int i = 0; i < m_feeds.size(); ++i) {
        new QTreeWidgetItem(m_feedTable);
        updateFeedRow(i);
    }

    if (keep >= 0 && keep < m_feeds.size())
        m_feedTable->setCurrentItem(m_feedTable->topLevelItem(keep));
}

void OptionsDialog::updateFeedRow(int index)
{
    if (!m_feedTable || index < 0 || index >= m_feeds.size())
        return;
    QTreeWidgetItem* item = m_feedTable->topLevelItem(index);
    if (item == nullptr)
        return;

    const QCborMap& feed = m_feeds.at(index);
    const bool isUrl = feed.value(QStringLiteral("kind")).toString() == QLatin1String("url");

    item->setText(0, feed.value(QStringLiteral("name")).toString());
    item->setText(1, isUrl ? feed.value(QStringLiteral("displayUrl")).toString()
                           : feed.value(QStringLiteral("query")).toString());
    item->setText(2, tr("%1 min")
                         .arg(feed.value(QStringLiteral("intervalMinutes")).toInteger(30)));

    const qint64 polled = feed.value(QStringLiteral("lastPolled")).toInteger(0);
    const QString error = feed.value(QStringLiteral("lastError")).toString();
    if (feed.value(QStringLiteral("polling")).toBool())
        item->setText(3, tr("checking…"));
    else if (!error.isEmpty())
        item->setText(3, error);
    else if (polled > 0)
        item->setText(3, epochToDisplayString(polled));
    else
        item->setText(3, tr("never"));

    // Greyed rather than hidden: a disabled feed still has history worth seeing.
    const bool enabled = feed.value(QStringLiteral("enabled")).toBool(true);
    for (int col = 0; col < m_feedTable->columnCount(); ++col)
        item->setForeground(col, enabled ? QBrush() : QBrush(Qt::gray));
}

void OptionsDialog::selectFeed(int index)
{
    m_currentFeed = index;
    populateFeedDetails(index);

    const bool have = index >= 0 && index < m_feeds.size();
    if (m_feedRemoveBtn)
        m_feedRemoveBtn->setEnabled(have);
    if (m_feedCheckBtn)
        m_feedCheckBtn->setEnabled(have);
    if (m_feedShowBtn)
        m_feedShowBtn->setEnabled(have);
}

void OptionsDialog::populateFeedDetails(int index)
{
    if (!m_feedNameEdit)
        return;

    const bool have = index >= 0 && index < m_feeds.size();
    const QCborMap feed = have ? m_feeds.at(index) : QCborMap{};

    const QSignalBlocker b1(m_feedNameEdit);
    const QSignalBlocker b2(m_feedKindCombo);
    const QSignalBlocker b3(m_feedQueryEdit);
    const QSignalBlocker b4(m_feedCategoriesEdit);
    const QSignalBlocker b5(m_feedIndexersEdit);
    const QSignalBlocker b6(m_feedUrlEdit);
    const QSignalBlocker b7(m_feedAcceptEdit);
    const QSignalBlocker b8(m_feedRejectEdit);
    const QSignalBlocker b9(m_feedMinSizeSpin);
    const QSignalBlocker b10(m_feedMaxSizeSpin);
    const QSignalBlocker b11(m_feedMaxAgeSpin);
    const QSignalBlocker b12(m_feedIntervalSpin);
    const QSignalBlocker b13(m_feedEnabledCheck);
    const QSignalBlocker b14(m_feedGrabExistingCheck);
    const QSignalBlocker b15(m_feedDownloadCategoryCombo);
    const QSignalBlocker b16(m_feedNetworkCombo);
    const QSignalBlocker b17(m_feedActionCombo);
    const QSignalBlocker b18(m_feedHistorySpin);

    m_feedNameEdit->setText(feed.value(QStringLiteral("name")).toString());
    const bool isUrl = feed.value(QStringLiteral("kind")).toString() == QLatin1String("url");
    m_feedKindCombo->setCurrentIndex(isUrl ? 1 : 0);
    m_feedQueryEdit->setText(feed.value(QStringLiteral("query")).toString());

    QStringList categories;
    for (const auto& cat : feed.value(QStringLiteral("categories")).toArray())
        categories.append(QString::number(cat.toInteger(0)));
    m_feedCategoriesEdit->setText(categories.join(QStringLiteral(", ")));

    QStringList indexers;
    for (const auto& name : feed.value(QStringLiteral("indexers")).toArray())
        indexers.append(name.toString());
    m_feedIndexersEdit->setText(indexers.join(QStringLiteral(", ")));

    // Arrives redacted, and is sent back only when the user retypes it — the
    // same round-trip rule the indexer API key uses, because it *is* one.
    m_feedUrlEdit->setText(feed.value(QStringLiteral("displayUrl")).toString());
    const int netRow = m_feedNetworkCombo->findData(
        feed.value(QStringLiteral("network")).toString(QStringLiteral("auto")));
    m_feedNetworkCombo->setCurrentIndex(netRow >= 0 ? netRow : 0);
    m_feedAcceptEdit->setText(feed.value(QStringLiteral("accept")).toString());
    m_feedRejectEdit->setText(feed.value(QStringLiteral("reject")).toString());
    m_feedMinSizeSpin->setValue(
        int(feed.value(QStringLiteral("minSize")).toInteger(0) / (1024 * 1024)));
    m_feedMaxSizeSpin->setValue(
        int(feed.value(QStringLiteral("maxSize")).toInteger(0) / (1024 * 1024)));
    m_feedMaxAgeSpin->setValue(int(feed.value(QStringLiteral("maxAgeDays")).toInteger(0)));
    m_feedIntervalSpin->setValue(
        int(feed.value(QStringLiteral("intervalMinutes")).toInteger(30)));
    m_feedEnabledCheck->setChecked(feed.value(QStringLiteral("enabled")).toBool(true));
    m_feedGrabExistingCheck->setChecked(
        feed.value(QStringLiteral("grabExisting")).toBool(false));
    m_feedActionCombo->setCurrentIndex(feed.value(QStringLiteral("listOnly")).toBool(false) ? 1 : 0);
    m_feedHistorySpin->setValue(int(feed.value(QStringLiteral("historyLimit"))
                                        .toInteger(IndexerFeed::kDefaultHistory)));

    // findData, not an index: the combo holds category *indices* as item data,
    // and a feed can name one the list no longer has. -1 then falls back to
    // "No category" rather than silently selecting whoever took the slot.
    const int wantCat = int(feed.value(QStringLiteral("downloadCategory")).toInteger(0));
    const int catRow = m_feedDownloadCategoryCombo->findData(wantCat);
    m_feedDownloadCategoryCombo->setCurrentIndex(catRow >= 0 ? catRow : 0);

    // The kind decides which half of the form applies — but with nothing
    // selected neither does, so `have` gates both.
    m_feedUrlEdit->setEnabled(have && isUrl);
    m_feedNetworkCombo->setEnabled(have && isUrl);
    m_feedQueryEdit->setEnabled(have && !isUrl);
    m_feedCategoriesEdit->setEnabled(have && !isUrl);
    m_feedIndexersEdit->setEnabled(have && !isUrl);

    for (QWidget* w : {static_cast<QWidget*>(m_feedNameEdit),
                       static_cast<QWidget*>(m_feedKindCombo),
                       static_cast<QWidget*>(m_feedAcceptEdit),
                       static_cast<QWidget*>(m_feedRejectEdit),
                       static_cast<QWidget*>(m_feedMinSizeSpin),
                       static_cast<QWidget*>(m_feedMaxSizeSpin),
                       static_cast<QWidget*>(m_feedMaxAgeSpin),
                       static_cast<QWidget*>(m_feedIntervalSpin),
                       static_cast<QWidget*>(m_feedEnabledCheck),
                       static_cast<QWidget*>(m_feedActionCombo),
                       static_cast<QWidget*>(m_feedHistorySpin)}) {
        w->setEnabled(have);
    }
    updateFeedModeControls();

    if (m_feedStatusLabel) {
        const qint64 matched = feed.value(QStringLiteral("lastMatched")).toInteger(0);
        const qint64 seen = feed.value(QStringLiteral("seenCount")).toInteger(0);
        const qint64 listed = feed.value(QStringLiteral("itemCount")).toInteger(0);
        m_feedStatusLabel->setText(
            have ? tr("%1 queued on the last check; %2 releases remembered, %3 listed.")
                       .arg(matched).arg(seen).arg(listed)
                 : QString());
    }
}

void OptionsDialog::applyFeedDetails()
{
    if (m_currentFeed < 0 || m_currentFeed >= m_feeds.size() || !m_feedNameEdit)
        return;

    QCborMap feed = m_feeds.at(m_currentFeed);
    feed.insert(QStringLiteral("name"), m_feedNameEdit->text().trimmed());
    feed.insert(QStringLiteral("kind"),
                m_feedKindCombo->currentIndex() == 1 ? QStringLiteral("url")
                                                     : QStringLiteral("search"));
    feed.insert(QStringLiteral("query"), m_feedQueryEdit->text().trimmed());

    QCborArray categories;
    const auto catParts = m_feedCategoriesEdit->text().split(QLatin1Char(','),
                                                             Qt::SkipEmptyParts);
    for (const QString& part : catParts) {
        bool ok = false;
        const int value = part.trimmed().toInt(&ok);
        if (ok)
            categories.append(value);
    }
    feed.insert(QStringLiteral("categories"), categories);

    QCborArray indexers;
    const auto nameParts = m_feedIndexersEdit->text().split(QLatin1Char(','),
                                                            Qt::SkipEmptyParts);
    for (const QString& part : nameParts) {
        if (!part.trimmed().isEmpty())
            indexers.append(part.trimmed());
    }
    feed.insert(QStringLiteral("indexers"), indexers);

    // Only sent when the user actually typed one. SetIndexerFeeds reads a
    // *missing* url as "keep the stored one", which is what lets the dialog
    // round-trip a feed whose address it was only ever shown redacted.
    const QString typedUrl = m_feedUrlEdit->text().trimmed();
    if (typedUrl != feed.value(QStringLiteral("displayUrl")).toString()) {
        feed.insert(QStringLiteral("url"), typedUrl);
        feed.insert(QStringLiteral("displayUrl"), typedUrl);
    }   // else a url typed earlier stays until it was sent

    feed.insert(QStringLiteral("network"), m_feedNetworkCombo->currentData().toString());
    feed.insert(QStringLiteral("accept"), m_feedAcceptEdit->text());
    feed.insert(QStringLiteral("reject"), m_feedRejectEdit->text());
    feed.insert(QStringLiteral("minSize"),
                qint64(m_feedMinSizeSpin->value()) * 1024 * 1024);
    feed.insert(QStringLiteral("maxSize"),
                qint64(m_feedMaxSizeSpin->value()) * 1024 * 1024);
    feed.insert(QStringLiteral("maxAgeDays"), m_feedMaxAgeSpin->value());
    feed.insert(QStringLiteral("intervalMinutes"), m_feedIntervalSpin->value());
    feed.insert(QStringLiteral("enabled"), m_feedEnabledCheck->isChecked());
    feed.insert(QStringLiteral("grabExisting"), m_feedGrabExistingCheck->isChecked());
    feed.insert(QStringLiteral("listOnly"), m_feedActionCombo->currentIndex() == 1);
    feed.insert(QStringLiteral("historyLimit"), m_feedHistorySpin->value());
    feed.insert(QStringLiteral("downloadCategory"),
                m_feedDownloadCategoryCombo->currentData().toInt());

    m_feeds[m_currentFeed] = feed;
    updateFeedRow(m_currentFeed);
}

void OptionsDialog::addFeed()
{
    applyFeedDetails();

    QCborMap feed;
    feed.insert(QStringLiteral("name"), tr("New feed"));
    feed.insert(QStringLiteral("kind"), QStringLiteral("search"));
    feed.insert(QStringLiteral("enabled"), true);
    feed.insert(QStringLiteral("intervalMinutes"), 30);
    // Off, and the whole safety argument rests on it staying that way by
    // default: everything an indexer still lists is new to a feed that has never
    // run.
    feed.insert(QStringLiteral("grabExisting"), false);
    m_feeds.append(feed);

    refreshFeedTable();
    selectFeed(int(m_feeds.size()) - 1);
    if (m_feedNameEdit) {
        m_feedNameEdit->setFocus();
        m_feedNameEdit->selectAll();
    }
    markDirty();
}

void OptionsDialog::removeFeed()
{
    if (m_currentFeed < 0 || m_currentFeed >= m_feeds.size())
        return;

    m_feeds.removeAt(m_currentFeed);
    const int next = qMin(m_currentFeed, int(m_feeds.size()) - 1);
    m_currentFeed = -1;
    refreshFeedTable();
    selectFeed(next);
    markDirty();
}

void OptionsDialog::checkFeedNow()
{
    if (!m_ipc || m_currentFeed < 0 || m_currentFeed >= m_feeds.size())
        return;

    // The daemon polls the feed it has stored, so an edit that is still only in
    // this dialog would be checked in its old form. Save first.
    saveFeeds();

    const QString name = m_feeds.at(m_currentFeed).value(QStringLiteral("name")).toString();
    Ipc::IpcMessage msg(Ipc::IpcMsgType::PollIndexerFeedNow);
    msg.append(name);
    m_ipc->sendRequest(std::move(msg), [this, self = QPointer<OptionsDialog>(this), name](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            AsyncMessageBox::warning(this, tr("Feeds"),
                                 resp.fieldString(1).isEmpty()
                                     ? tr("\"%1\" could not be checked.").arg(name)
                                     : resp.fieldString(1));
            return;
        }
        if (m_feedStatusLabel)
            m_feedStatusLabel->setText(tr("Checking \"%1\"…").arg(name));
    });
}

void OptionsDialog::showFeed()
{
    if (!m_ipc || m_currentFeed < 0 || m_currentFeed >= m_feeds.size())
        return;

    // The daemon lists the feed it has stored: save edits first.
    if (m_applyBtn->isEnabled()) {
        onApply();
        if (m_applyBtn->isEnabled())
            return;   // a page refused its values
    }
    const QString name = m_feeds.at(m_currentFeed).value(QStringLiteral("name")).toString();
    if (name.isEmpty())
        return;
    emit showFeedRequested(name);
    accept();
}

void OptionsDialog::updateFeedModeControls()
{
    const bool queues = m_currentFeed >= 0 && m_currentFeed < m_feeds.size()
                        && m_feedActionCombo->currentIndex() == 0;
    m_feedGrabExistingCheck->setEnabled(queues);
    m_feedDownloadCategoryCombo->setEnabled(queues);
}

void OptionsDialog::applyFeedStatus(const QCborMap& status)
{
    const QString name = status.value(QStringLiteral("name")).toString();
    for (int i = 0; i < m_feeds.size(); ++i) {
        if (m_feeds.at(i).value(QStringLiteral("name")).toString() != name)
            continue;

        QCborMap feed = m_feeds.at(i);
        for (const auto& key : {QStringLiteral("lastPolled"), QStringLiteral("lastError"),
                                QStringLiteral("lastMatched"), QStringLiteral("seenCount"),
                                QStringLiteral("itemCount"), QStringLiteral("polling")}) {
            feed.insert(key, status.value(key));
        }
        m_feeds[i] = feed;
        updateFeedRow(i);
        if (i == m_currentFeed)
            populateFeedDetails(i);
        return;
    }
}

void OptionsDialog::refreshIndexerTable()
{
    if (!m_indexerTable)
        return;

    const QSignalBlocker block(m_indexerTable);
    const int keep = m_currentIndexer;
    m_indexerTable->clear();

    for (int i = 0; i < m_indexers.size(); ++i) {
        new QTreeWidgetItem(m_indexerTable);
        updateIndexerRow(i);
    }

    if (keep >= 0 && keep < m_indexerTable->topLevelItemCount())
        m_indexerTable->setCurrentItem(m_indexerTable->topLevelItem(keep));
}

void OptionsDialog::updateIndexerRow(int index)
{
    if (!m_indexerTable || index < 0 || index >= m_indexers.size()
        || index >= m_indexerTable->topLevelItemCount())
        return;

    QTreeWidgetItem* item = m_indexerTable->topLevelItem(index);
    const QCborMap& ix = m_indexers.at(index);

    static const char* kindNames[] = {
        QT_TR_NOOP("Newznab"), QT_TR_NOOP("Torznab"), QT_TR_NOOP("Both")
    };
    const auto kind = int(ix.value(QStringLiteral("kind")).toInteger(0));

    item->setText(0, ix.value(QStringLiteral("name")).toString());
    item->setText(1, ix.value(QStringLiteral("url")).toString());
    item->setText(2, tr(kindNames[(kind >= 0 && kind <= 2) ? kind : 0]));
    // Whether there is a key (typed, or stored and still usable), never the key. The
    // daemon does not send it and the GUI has nowhere to get one.
    const bool hasKey = ix.contains(QStringLiteral("apiKey")) || storedKeyState(ix) == StoredSecret::Kept;
    item->setText(3, hasKey ? tr("yes") : tr("no"));

    const bool on = ix.value(QStringLiteral("enabled")).toBool(true);
    for (int c = 0; c < m_indexerTable->columnCount(); ++c) {
        if (on)
            item->setData(c, Qt::ForegroundRole, QVariant());
        else
            item->setForeground(c, palette().brush(QPalette::Disabled, QPalette::Text));
    }
}

void OptionsDialog::selectIndexer(int index)
{
    if (index < 0 || index >= m_indexerTable->topLevelItemCount())
        index = -1;
    {
        const QSignalBlocker block(m_indexerTable);
        m_indexerTable->setCurrentItem(
            index >= 0 ? m_indexerTable->topLevelItem(index) : nullptr);
    }
    populateIndexerDetails(index);
}

void OptionsDialog::populateIndexerDetails(int index)
{
    m_currentIndexer = (index >= 0 && index < m_indexers.size()) ? index : -1;

    if (m_indexerTestResult) {
        m_indexerTestResult->clear();
        m_indexerTestResult->setStyleSheet(QString{});
    }

    const bool have = m_currentIndexer >= 0;
    for (QWidget* w : {static_cast<QWidget*>(m_indexerNameEdit),
                       static_cast<QWidget*>(m_indexerUrlEdit),
                       static_cast<QWidget*>(m_indexerApiKeyEdit),
                       static_cast<QWidget*>(m_indexerKindCombo),
                       static_cast<QWidget*>(m_indexerEntryEnabledCheck),
                       static_cast<QWidget*>(m_indexerTestBtn),
                       static_cast<QWidget*>(m_indexerRemoveBtn)}) {
        w->setEnabled(have);
    }

    const QSignalBlocker b1(m_indexerNameEdit), b2(m_indexerUrlEdit),
        b3(m_indexerApiKeyEdit), b4(m_indexerKindCombo), b5(m_indexerEntryEnabledCheck);

    if (!have) {
        m_indexerNameEdit->clear();
        m_indexerUrlEdit->clear();
        m_indexerApiKeyEdit->clear();
        m_indexerApiKeyEdit->setPlaceholderText(QString{});
        m_indexerKindCombo->setCurrentIndex(0);
        m_indexerEntryEnabledCheck->setChecked(false);
        return;
    }

    const QCborMap& ix = m_indexers.at(m_currentIndexer);
    m_indexerNameEdit->setText(ix.value(QStringLiteral("name")).toString());
    m_indexerUrlEdit->setText(ix.value(QStringLiteral("url")).toString());
    m_indexerKindCombo->setCurrentIndex(int(ix.value(QStringLiteral("kind")).toInteger(0)));
    m_indexerEntryEnabledCheck->setChecked(ix.value(QStringLiteral("enabled")).toBool(true));

    // The field starts empty even when a key is stored, because the daemon never
    // sends it. The placeholder says so — otherwise an empty box reads as "no key
    // configured" and the user retypes one they already have.
    m_indexerApiKeyEdit->setText(ix.value(QStringLiteral("apiKey")).toString());
    updateIndexerKeyHint();
}

void OptionsDialog::applyIndexerDetails()
{
    if (m_currentIndexer < 0 || m_currentIndexer >= m_indexers.size())
        return;

    QCborMap ix = m_indexers.at(m_currentIndexer);
    ix.insert(QStringLiteral("name"), m_indexerNameEdit->text().trimmed());
    ix.insert(QStringLiteral("url"), m_indexerUrlEdit->text().trimmed());
    ix.insert(QStringLiteral("kind"), m_indexerKindCombo->currentIndex());
    ix.insert(QStringLiteral("enabled"), m_indexerEntryEnabledCheck->isChecked());

    // An empty field means "keep the stored key", so the field is only written
    // when the user actually typed one. SetIndexers reads a *missing* apiKey the
    // same way — sending an empty string would erase the key instead.
    const QString typed = m_indexerApiKeyEdit->text();
    if (!typed.isEmpty())
        ix.insert(QStringLiteral("apiKey"), typed);
    else
        ix.remove(QStringLiteral("apiKey"));

    m_indexers[m_currentIndexer] = ix;
}

void OptionsDialog::addIndexer()
{
    if (m_indexers.size() >= Preferences::kMaxIndexers) {
        QMessageBox::information(this, tr("Indexers"),
                                 tr("At most %1 indexers can be configured.")
                                     .arg(Preferences::kMaxIndexers));
        return;
    }

    applyIndexerDetails();

    QCborMap fresh;
    fresh.insert(QStringLiteral("name"), tr("New indexer"));
    fresh.insert(QStringLiteral("url"), QString{});
    fresh.insert(QStringLiteral("kind"), int(IndexerKind::Newznab));
    fresh.insert(QStringLiteral("enabled"), true);
    fresh.insert(QStringLiteral("hasApiKey"), false);
    m_indexers.append(fresh);

    refreshIndexerTable();
    selectIndexer(int(m_indexers.size()) - 1);
    m_indexerUrlEdit->setFocus();
    markDirty();
}

void OptionsDialog::removeIndexer()
{
    if (m_currentIndexer < 0 || m_currentIndexer >= m_indexers.size())
        return;

    m_indexers.removeAt(m_currentIndexer);
    m_currentIndexer = -1;
    refreshIndexerTable();
    selectIndexer(m_indexerTable->topLevelItemCount() > 0 ? 0 : -1);
    markDirty();
}

void OptionsDialog::testIndexer()
{
    if (!m_ipc || m_currentIndexer < 0)
        return;

    applyIndexerDetails();
    const QCborMap ix = m_indexers.at(m_currentIndexer);
    if (ix.value(QStringLiteral("url")).toString().trimmed().isEmpty()) {
        m_indexerTestResult->setText(tr("Enter an API URL first."));
        return;
    }

    m_indexerTestBtn->setEnabled(false);
    m_indexerTestResult->setText(tr("Contacting the indexer…"));
    m_indexerTestResult->setStyleSheet(QString{});

    Ipc::IpcMessage msg(Ipc::IpcMsgType::TestIndexer);
    msg.append(ix);
    m_ipc->sendRequest(std::move(msg), [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        m_indexerTestBtn->setEnabled(m_currentIndexer >= 0);
        if (!resp.isValid()) {
            m_indexerTestResult->clear();   // connection dropped: no verdict either way
            return;
        }
        if (!resp.fieldBool(0)) {
            m_indexerTestResult->setText(resp.fieldString(1));
            m_indexerTestResult->setStyleSheet(QStringLiteral("color: %1;").arg(roleColorName(TextRole::Error)));
            revealTestResult(m_indexerTestResult);
            return;
        }
        const QCborArray result = resp.fieldArray(1);
        const bool ok = result.at(0).toBool(false);
        // The indexer's own words: "Incorrect user credentials" says which field
        // to fix, where "Unauthorized" leaves the user guessing.
        m_indexerTestResult->setText(ok ? result.at(1).toString()
                                        : result.at(2).toString());
        m_indexerTestResult->setStyleSheet(
            ok ? QStringLiteral("color: %1;").arg(roleColorName(TextRole::Good)) : QStringLiteral("color: %1;").arg(roleColorName(TextRole::Error)));
        revealTestResult(m_indexerTestResult);
    });
}

/// Bring a test result into view.
///
/// A provider answers with its own status line, so the text is unbounded: "502
/// Authentication Failed" fits on one line, a certificate mismatch does not. The label
/// wraps, but its extra lines never reach QLayout::minimumSize() -- only heightForWidth()
/// knows about them -- so nothing above notices that the row grew.
///
/// This used to grow the window instead, because the page had no scrollbar and its
/// trailing stretch was already at zero. It has one now, so the answer is to scroll to
/// the message rather than to ratchet the dialog's minimum height up for the rest of the
/// session with nothing able to give it back.
void OptionsDialog::revealTestResult(QLabel* result)
{
    QWidget* group = result ? result->parentWidget() : nullptr;
    if (!group || !group->layout())
        return;

    // The label's new text has not reached the cached heights yet: setText() only
    // invalidates the *widget's* layout and posts a LayoutRequest, so the nested row
    // layout still answers with the height the previous message needed. Invalidate the
    // whole subtree, or the scroll below is one message stale.
    invalidateLayoutTree(group->layout());

    for (QWidget* w = result->parentWidget(); w; w = w->parentWidget()) {
        if (auto* area = qobject_cast<QScrollArea*>(w)) {
            area->ensureWidgetVisible(result);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// BitTorrent pages: general, Connection, Bandwidth
// ---------------------------------------------------------------------------

#ifdef EMULE_HAVE_BITTORRENT
QWidget* OptionsDialog::createBitTorrentPage()
{
    auto* page = new QWidget(this);
    auto* mainLayout = new QVBoxLayout(page);
    mainLayout->setContentsMargins(4, 4, 4, 4);

    m_btEnabledCheck = new QCheckBox(tr("Enable BitTorrent"), page);
    m_btEnabledCheck->setToolTip(
        tr("Runs the BitTorrent engine in the core. Off, the engine stops: no torrent "
           "is downloaded or seeded and the BitTorrent port is closed. Torrents stay "
           "in the list and continue when it is switched on again."));
    m_btSingleCheck = Ed3kOptionsPages::singleTransferCheck(tr("Torrents"), page);
    auto* enableRow = new QHBoxLayout;
    enableRow->addWidget(m_btEnabledCheck);
    enableRow->addWidget(m_btSingleCheck);
    enableRow->addStretch();
    mainLayout->addLayout(enableRow);
    m_btPeersCheck = new QCheckBox(tr("Show peers in Transfers window"), page);
    mainLayout->addWidget(m_btPeersCheck);

    // -- Folder -------------------------------------------------------------
    auto* dirGroup = new QGroupBox(tr("Download folder"), page);
    auto* dirLayout = new QVBoxLayout(dirGroup);
    auto* dirRow = new QHBoxLayout;
    dirLayout->addLayout(dirRow);
    m_btDownloadDirEdit = new QLineEdit(dirGroup);
    m_btDownloadDirEdit->setPlaceholderText(tr("Incoming folder"));
    m_btDownloadDirEdit->setToolTip(tr("Leave empty to save torrents to the incoming folder."));
    dirRow->addWidget(m_btDownloadDirEdit, 1);
    m_btDownloadDirBrowse = new QPushButton(tr("Browse…"), dirGroup);
    dirRow->addWidget(m_btDownloadDirBrowse);
    mainLayout->addWidget(dirGroup);

    // -- Sharing on eD2K / Kad (btShareMode) --------------------------------
    auto* shareGroup = new QGroupBox(tr("Share finished torrents on eD2K and Kad"), page);
    shareGroup->setToolTip(
        tr("Finished torrents are shared like other completed downloads, also on ed3k.\n\n"
           "Torrent files left out are never shared there, also inside the incoming folder. "
           "Seeding on BitTorrent goes on either way."));
    auto* shareLayout = new QVBoxLayout(shareGroup);
    m_btShareGroup = new QButtonGroup(shareGroup);
    {
        auto* none = new QRadioButton(tr("Don't share"), shareGroup);
        auto* pub = new QRadioButton(tr("Share public torrents"), shareGroup);
        pub->setToolTip(tr("Private tracker torrents (ALT) and I2P torrents are not shared."));
        auto* all = new QRadioButton(tr("Share all torrents, including private tracker (ALT) and I2P torrents"), shareGroup);
        all->setToolTip(tr("Private tracker torrents also join ed3k as file sets: their info hash is published "
                           "on ed3k, and ed3k nodes can download them without the tracker. Some trackers forbid this."));
        int id = 0;
        for (QRadioButton* r : {none, pub, all}) {
            m_btShareGroup->addButton(r, id++);
            shareLayout->addWidget(r);
        }
        all->setChecked(true);
    }
    mainLayout->addWidget(shareGroup);

    // -- New torrents -------------------------------------------------------
    auto* addGroup = new QGroupBox(tr("New torrents"), page);
    auto* addLayout = new QVBoxLayout(addGroup);
    m_btStopAfterMetadataCheck = new QCheckBox(tr("Stop after metadata to pick the files"), addGroup);
    m_btStopAfterMetadataCheck->setToolTip(
        tr("A magnet link fetches its file list, then stops before any file downloads; "
           "a .torrent file is added stopped. Untick the files to skip in the Files list, "
           "then resume. The add dialogs can change it for each torrent."));
    addLayout->addWidget(m_btStopAfterMetadataCheck);
    m_btSelectedFileOnlyCheck =
        new QCheckBox(tr("Download only the selected file of a torrent search result"), addGroup);
    m_btSelectedFileOnlyCheck->setToolTip(
        tr("Search results list a torrent once as a whole and once per file in it.\n\n"
           "With this on, downloading one file's row fetches only that file and skips "
           "the others. Picking another file of the same torrent later switches it on "
           "in the listed torrent.\n\n"
           "The Details window lets you choose the files either way."));
    addLayout->addWidget(m_btSelectedFileOnlyCheck);
    {
        auto* row = new QHBoxLayout;
        m_btDefaultTrackersLabel = new QLabel(addGroup);
        auto* edit = new QPushButton(tr("Default Trackers..."), addGroup);
        const QString tip = tr("Added to new public torrents, .torrent files and magnet links. Private "
                               "tracker torrents (ALT) and I2P torrents get none; a magnet link gets "
                               "them once its file list shows it is public. Torrents already in the "
                               "list keep their trackers.");
        m_btDefaultTrackersLabel->setToolTip(tip);
        edit->setToolTip(tip);
        connect(edit, &QPushButton::clicked, this, &OptionsDialog::editBtDefaultTrackers);
        row->addWidget(m_btDefaultTrackersLabel, 1);
        row->addWidget(edit);
        addLayout->addLayout(row);
        updateBtDefaultTrackersLabel();
    }
    {
        // .torrent watch folder (BtWatchFolder), like Usenet's for .nzb
        auto* row = new QHBoxLayout;
        row->addWidget(new QLabel(tr("Watch folder:"), addGroup));
        m_btWatchDirEdit = new QLineEdit(addGroup);
        m_btWatchDirEdit->setPlaceholderText(tr("No folder is being watched"));
        m_btWatchDirEdit->setToolTip(
            tr(".torrent files dropped into this folder are added with the defaults above, then "
               "moved to its _processed folder (or _failed when unusable). A file is only read once "
               "it has stopped changing.\n\nIt cannot be inside your temp, incoming or "
               "configuration folders: the daemon writes there itself."));
        row->addWidget(m_btWatchDirEdit, 1);
        auto* browse = new QPushButton(tr("Browse…"), addGroup);
        row->addWidget(browse);
        addLayout->addLayout(row);
        connect(m_btWatchDirEdit, &QLineEdit::textEdited, this, &OptionsDialog::markDirty);
        connect(browse, &QPushButton::clicked, this, [this] {
            const QString dir = FolderPickerDialog::getExistingDirectory(
                this, m_ipc, QStringLiteral("btWatchDir"), tr("Watch folder"), m_btWatchDirEdit->text());
            if (dir.isEmpty())
                return;
            m_btWatchDirEdit->setText(dir);
            markDirty();
        });
    }
    mainLayout->addWidget(addGroup);

    // -- Queue --------------------------------------------------------------
    auto* queueGroup = new QGroupBox(tr("Queue"), page);
    auto* queueForm = new QFormLayout(queueGroup);

    m_btMaxActiveDownSpin = new QSpinBox(queueGroup);
    m_btMaxActiveDownSpin->setRange(1, 100);
    queueForm->addRow(tr("Active downloads:"), m_btMaxActiveDownSpin);

    m_btMaxActiveSeedSpin = new QSpinBox(queueGroup);
    m_btMaxActiveSeedSpin->setRange(0, 100);
    queueForm->addRow(tr("Active seeds:"), m_btMaxActiveSeedSpin);

    mainLayout->addWidget(queueGroup);

    // -- Seeding ------------------------------------------------------------
    auto* seedGroup = new QGroupBox(tr("Seeding"), page);
    auto* seedForm = new QFormLayout(seedGroup);

    m_btSeedRatioSpin = new QDoubleSpinBox(seedGroup);
    m_btSeedRatioSpin->setRange(0.0, Preferences::kMaxBtSeedRatioPercent / 100.0);
    m_btSeedRatioSpin->setDecimals(2);
    m_btSeedRatioSpin->setSingleStep(0.1);
    m_btSeedRatioSpin->setSpecialValueText(tr("No limit"));
    m_btSeedRatioSpin->setToolTip(
        tr("Stop seeding a torrent once it has uploaded this many times its size."));
    seedForm->addRow(tr("Stop at share ratio:"), m_btSeedRatioSpin);

    m_btSeedTimeSpin = new QSpinBox(seedGroup);
    m_btSeedTimeSpin->setRange(0, Preferences::kMaxBtSeedTimeLimitMinutes);
    m_btSeedTimeSpin->setSuffix(tr(" min"));
    m_btSeedTimeSpin->setSpecialValueText(tr("No limit"));
    seedForm->addRow(tr("Stop after seeding for:"), m_btSeedTimeSpin);

    m_btSeedMinSeedsSpin = new QSpinBox(seedGroup);
    m_btSeedMinSeedsSpin->setRange(0, Preferences::kMaxBtSeedMinSeeds);
    m_btSeedMinSeedsSpin->setSpecialValueText(tr("No limit"));
    m_btSeedMinSeedsSpin->setToolTip(
        tr("Stop seeding a torrent once the tracker reports this many other seeds."));
    seedForm->addRow(tr("Stop at minimum seeds:"), m_btSeedMinSeedsSpin);

    mainLayout->addWidget(seedGroup);

    // -- Desktop integration --------------------------------------------------
    {
        auto* desktopGroup = new QGroupBox(tr("Desktop"), page);
        auto* desktopLayout = new QVBoxLayout(desktopGroup);
        m_associateTorrentCheck =
            new QCheckBox(tr("Open .torrent files and magnet links with eMule Qt"), desktopGroup);
#ifdef Q_OS_MACOS
        m_associateTorrentCheck->setToolTip(
            tr("Makes eMule Qt the default app for .torrent files and magnet: links. "
               "Turning it off hands them to another app that opens them, if there is one."));
#else
        m_associateTorrentCheck->setToolTip(
            tr("Claim .torrent files and magnet: links for this copy of eMule Qt. The setting "
               "is for you alone and needs no administrator. Shown off when another program "
               "took them since: ticking it takes them back."));
#endif
        desktopLayout->addWidget(m_associateTorrentCheck);
        mainLayout->addWidget(desktopGroup);
        connect(m_associateTorrentCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
#ifdef Q_OS_MACOS
        // the General page's "add clicked links without asking" covers magnets too (#119)
        connect(m_associateTorrentCheck, &QCheckBox::toggled, this, [this](bool on) {
            m_addLinksDirectCheck->setEnabled(on || (m_associateEd2kCheck && m_associateEd2kCheck->isChecked()));
        });
#endif
    }
    mainLayout->addStretch();

    // -- Wiring -------------------------------------------------------------
    connect(m_btEnabledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_btSingleCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_btPeersCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_btSingleCheck, &QCheckBox::toggled, this, &OptionsDialog::updateSingleTransferChecks);
    for (QSpinBox* box : {m_btMaxActiveDownSpin, m_btMaxActiveSeedSpin, m_btSeedTimeSpin, m_btSeedMinSeedsSpin})
        connect(box, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_btSeedRatioSpin, &QDoubleSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    connect(m_btDownloadDirEdit, &QLineEdit::textEdited, this, &OptionsDialog::markDirty);
    connect(m_btStopAfterMetadataCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_btShareGroup, &QButtonGroup::idClicked, this, &OptionsDialog::markDirty);
    connect(m_btSelectedFileOnlyCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    connect(m_btDownloadDirBrowse, &QPushButton::clicked, this, [this] {
        const QString dir = FolderPickerDialog::getExistingDirectory(
            this, m_ipc, QStringLiteral("btDownloadDir"), tr("BitTorrent download folder"),
            m_btDownloadDirEdit->text());
        if (dir.isEmpty())
            return;
        m_btDownloadDirEdit->setText(dir);
        markDirty();
    });

    return page;
}

QWidget* OptionsDialog::createBtConnectionPage()
{
    auto* page = new QWidget(this);
    auto* mainLayout = new QVBoxLayout(page);
    mainLayout->setContentsMargins(4, 4, 4, 4);

    // -- Port ---------------------------------------------------------------
    auto* portGroup = new QGroupBox(tr("Client Port"), page);
    auto* portForm = new QFormLayout(portGroup);

    auto* portRow = new QHBoxLayout;
    m_btPortSpin = new QSpinBox(portGroup);
    m_btPortSpin->setRange(1, 65535);
    m_btPortSpin->setValue(Preferences::kDefaultBtListenPort);
    m_btPortSpin->setToolTip(
        tr("Used for both TCP and UDP. Must differ from the eD2K ports, the web "
           "server port and the core port."));
    portRow->addWidget(m_btPortSpin);
    m_btRandomPortBtn = new QPushButton(tr("Random"), portGroup);
    m_btRandomPortBtn->setToolTip(
        tr("Picks a port that is free for TCP and UDP on this computer."));
    portRow->addWidget(m_btRandomPortBtn);
    portRow->addStretch();
    portForm->addRow(tr("Listen port (TCP/UDP):"), portRow);

    // own row: one row with all four buttons widened the dialog past 800 px
    auto* testRow = new QHBoxLayout;
    auto* btTestBtn = new QPushButton(tr("Test Ports"), portGroup);
    btTestBtn->setToolTip(
        tr("Asks emule-qt.org whether the port the core uses now is reachable over TCP and UDP. "
           "Apply a changed port first.")
        + QLatin1Char('\n') + PortTest::NetworkTest::othersText());
    connect(btTestBtn, &QPushButton::clicked, this, [this, btTestBtn] {
        PortTest::NetworkTest::run(m_ipc, this, btTestBtn, PortTest::Network::BitTorrent, /*others*/ true);
    });
    testRow->addWidget(btTestBtn);
    auto* btRouterBtn = new QPushButton(tr("Open Router"), portGroup);
    btRouterBtn->setToolTip(tr("Opens the web page of this computer's router, where ports are forwarded"));
    connect(btRouterBtn, &QPushButton::clicked, this, [this] { openRouterPage(); });
    testRow->addWidget(btRouterBtn);
    testRow->addStretch();
    portForm->addRow(QString(), testRow);

    m_btPortMappingCheck = new QCheckBox(tr("Map port with UPnP/NAT-PMP"), portGroup);
    m_btPortMappingCheck->setToolTip(
        tr("Forwards the BitTorrent port on the router. Needs \"Use UPnP to Setup "
           "Ports\" on the Connection page."));
    portForm->addRow(m_btPortMappingCheck);
    if (auto* vpn = VpnPromo::label(VpnPromo::Pitch::HighId, portGroup))
        portForm->addRow(vpn);

    mainLayout->addWidget(portGroup);

    // -- Encryption (like eD2K Protocol Obfuscation) ------------------------
    auto* encGroup = new QGroupBox(tr("Protocol Encryption"), page);
    auto* encLayout = new QVBoxLayout(encGroup);
    m_btEncryptionGroup = new QButtonGroup(encGroup);
    // ids match the btEncryption value
    const auto encRadio = [&](const QString& text, const QString& tip, int id) {
        auto* radio = new QRadioButton(text, encGroup);
        radio->setToolTip(tip);
        m_btEncryptionGroup->addButton(radio, id);
        encLayout->addWidget(radio);
    };
    encRadio(tr("Enable protocol encryption"),
             tr("Prefers encrypted peers and still accepts unencrypted ones."), 0);
    encRadio(tr("Allow encrypted connections only (not recommended)"),
             tr("Refuses unencrypted peers, which leaves fewer to download from."), 1);
    encRadio(tr("Disable protocol encryption"),
             tr("Connects without encryption only. Peers that require it cannot connect."), 2);
    m_btEncryptionGroup->button(0)->setChecked(true);
    mainLayout->addWidget(encGroup);

    // -- Peers --------------------------------------------------------------
    auto* peerGroup = new QGroupBox(tr("Peers"), page);
    auto* peerForm = new QFormLayout(peerGroup);

    m_btDhtCheck = new QCheckBox(tr("Find peers through the DHT"), peerGroup);
    peerForm->addRow(m_btDhtCheck);
    m_btLsdCheck = new QCheckBox(tr("Find peers on the local network (LSD)"), peerGroup);
    peerForm->addRow(m_btLsdCheck);
    m_btPexCheck = new QCheckBox(tr("Exchange peers with other clients (PEX)"), peerGroup);
    peerForm->addRow(m_btPexCheck);
    m_btAnnounceToAllCheck = new QCheckBox(tr("Announce to all trackers and tiers"), peerGroup);
    m_btAnnounceToAllCheck->setToolTip(
        tr("Asks every tracker of a torrent for peers. Off: only the first working tracker of each tier."));
    peerForm->addRow(m_btAnnounceToAllCheck);

    mainLayout->addWidget(peerGroup);

    // -- Bandwidth ----------------------------------------------------------
    auto* bwGroup = new QGroupBox(tr("Bandwidth"), page);
    auto* bwForm = new QFormLayout(bwGroup);

    m_btGlobalLimitsLabel = new QLabel(bwGroup);
    m_btGlobalLimitsLabel->setToolTip(tr("Set on the Connection page."));
    bwForm->addRow(tr("Global limits:"), m_btGlobalLimitsLabel);
    auto* note = new QLabel(
        tr("eD2K and Usenet come first. BitTorrent keeps its share while they are "
           "busy and uses all the bandwidth they leave idle."), bwGroup);
    note->setWordWrap(true);
    note->setEnabled(false);
    bwForm->addRow(note);

    const auto shareSpin = [bwGroup](const QString& tip) {
        auto* spin = new QSpinBox(bwGroup);
        spin->setRange(1, 99);
        spin->setSuffix(tr(" %"));
        spin->setValue(Preferences::kDefaultBtSharePercent);
        spin->setToolTip(tip);
        return spin;
    };
    m_btDownShareSpin = shareSpin(
        tr("How much of the global download limit BitTorrent keeps while eD2K or "
           "Usenet is also downloading. When they are idle, BitTorrent may use all of it."));
    bwForm->addRow(tr("Share of the download limit:"), m_btDownShareSpin);
    m_btUpShareSpin = shareSpin(
        tr("How much of the global upload limit BitTorrent keeps while eD2K is also "
           "uploading. When it is idle, BitTorrent may use all of it."));
    bwForm->addRow(tr("Share of the upload limit:"), m_btUpShareSpin);

    const auto rateSpin = [bwGroup] {
        auto* spin = new QSpinBox(bwGroup);
        spin->setRange(0, 1000000);
        spin->setSuffix(tr(" KB/s"));
        spin->setSpecialValueText(tr("No limit"));
        spin->setToolTip(
            tr("BitTorrent never goes above this, even with bandwidth to spare. "
               "At most the global limit."));
        return spin;
    };
    m_btMaxDownSpin = rateSpin();
    bwForm->addRow(tr("Max. download:"), m_btMaxDownSpin);
    m_btMaxUpSpin = rateSpin();
    bwForm->addRow(tr("Max. upload:"), m_btMaxUpSpin);

    mainLayout->addWidget(bwGroup);

    // -- Connection limits --------------------------------------------------
    auto* connGroup = new QGroupBox(tr("Connection Limits"), page);
    auto* connForm = new QFormLayout(connGroup);

    m_btMaxConnSpin = new QSpinBox(connGroup);
    m_btMaxConnSpin->setRange(2, Preferences::kMaxBtConnections);
    m_btMaxConnSpin->setValue(Preferences::kDefaultBtMaxConnections);
    m_btMaxConnSpin->setToolTip(tr("Peer connections of all torrents together."));
    connForm->addRow(tr("Max. connections:"), m_btMaxConnSpin);

    m_btMaxConnPerTorrentSpin = new QSpinBox(connGroup);
    m_btMaxConnPerTorrentSpin->setRange(2, Preferences::kMaxBtConnections);
    m_btMaxConnPerTorrentSpin->setValue(Preferences::kDefaultBtMaxConnectionsPerTorrent);
    connForm->addRow(tr("Max. connections per torrent:"), m_btMaxConnPerTorrentSpin);

    // upload slots = unchoked peers, as qBittorrent (#324)
    const auto slotSpin = [connGroup](int def, const QString& tip) {
        auto* spin = new QSpinBox(connGroup);
        spin->setRange(0, Preferences::kMaxBtConnections);
        spin->setSpecialValueText(tr("No limit"));
        spin->setValue(def);
        spin->setToolTip(tip);
        return spin;
    };
    m_btMaxUploadsSpin = slotSpin(Preferences::kDefaultBtMaxUploads,
                                  tr("Peers uploaded to at once, all torrents together."));
    connForm->addRow(tr("Max. upload slots:"), m_btMaxUploadsSpin);
    m_btMaxUploadsPerTorrentSpin = slotSpin(Preferences::kDefaultBtMaxUploadsPerTorrent,
                                            tr("Peers uploaded to at once, per torrent."));
    connForm->addRow(tr("Max. upload slots per torrent:"), m_btMaxUploadsPerTorrentSpin);

    mainLayout->addWidget(connGroup);
    mainLayout->addStretch();

    // -- Wiring -------------------------------------------------------------
    for (QCheckBox* box : {m_btPortMappingCheck, m_btDhtCheck, m_btLsdCheck, m_btPexCheck, m_btAnnounceToAllCheck})
        connect(box, &QCheckBox::toggled, this, &OptionsDialog::markDirty);
    for (QSpinBox* box : {m_btPortSpin, m_btMaxConnSpin, m_btMaxConnPerTorrentSpin,
                          m_btMaxUploadsSpin, m_btMaxUploadsPerTorrentSpin,
                          m_btDownShareSpin, m_btUpShareSpin, m_btMaxDownSpin, m_btMaxUpSpin})
        connect(box, &QSpinBox::valueChanged, this, &OptionsDialog::markDirty);
    // Live from the eD2K Connection page, built before this one
    for (QSlider* slider : {m_downloadLimitSlider, m_uploadLimitSlider})
        connect(slider, &QSlider::valueChanged, this, &OptionsDialog::updateBtGlobalLimits);
    for (QCheckBox* box : {m_downloadLimitCheck, m_uploadLimitCheck, m_limitBtCheck})
        connect(box, &QCheckBox::toggled, this, &OptionsDialog::updateBtGlobalLimits);
    updateBtGlobalLimits();
    connect(m_btEncryptionGroup, &QButtonGroup::idToggled, this, &OptionsDialog::markDirty);
    connect(m_btRandomPortBtn, &QPushButton::clicked, this, [this] {
        // Probes this computer only; a remote core may still find it taken
        const QList<int> others{m_tcpPortSpin->value(), udpPortValue(),
                                m_webPortSpin->value(), m_corePortSpin->value()};
        m_btPortSpin->setValue(Preferences::randomPort([&others](uint16 port) {
            return !others.contains(int(port)) && Preferences::tcpPortFree(port)
                   && Preferences::udpPortFree(port);
        }));
    });

    return page;
}
#endif

QWidget* OptionsDialog::createExtendedPage()
{
    auto* page = new QWidget(this);
    auto* outerLayout = new QVBoxLayout(page);
    outerLayout->setContentsMargins(4, 4, 4, 4);

    // --- Warning text ---
    auto* warning = new QLabel(
        tr("Warning: Do not change these settings unless you know what you "
           "are doing. Otherwise you can easily make things worse for "
           "yourself. eMule will run fine without adjusting any of these "
           "settings."), page);
    warning->setWordWrap(true);
    auto warnPal = warning->palette();
    warnPal.setColor(QPalette::WindowText, themed(QColor(0x80, 0x00, 0x00), QColor(0xFF, 0x6B, 0x6B)));
    warning->setPalette(warnPal);
    outerLayout->addWidget(warning);

    // --- Scrollable area ---
    auto* scrollWidget = new QWidget(page);
    auto* scrollLayout = new QVBoxLayout(scrollWidget);
    scrollLayout->setContentsMargins(0, 0, 0, 0);

    auto* scrollArea = new QScrollArea(page);
    scrollArea->setWidget(scrollWidget);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::Box);

    // --- TCP/IP connections group ---
    auto* tcpGroup = new QGroupBox(tr("TCP/IP connections"), scrollWidget);
    auto* tcpLayout = new QVBoxLayout(tcpGroup);
    tcpLayout->setContentsMargins(20, 4, 4, 4);

    auto* tcpRow1 = new QHBoxLayout;
    tcpRow1->addWidget(new QLabel(tr("Max. new connections / 5 secs.:"), tcpGroup));
    m_maxConPerFiveSpin = new QSpinBox(tcpGroup);
    m_maxConPerFiveSpin->setRange(1, 50);   // core clamps to 1-50 on load
    tcpRow1->addWidget(m_maxConPerFiveSpin);
    tcpRow1->addStretch();
    tcpLayout->addLayout(tcpRow1);

    auto* tcpRow2 = new QHBoxLayout;
    tcpRow2->addWidget(new QLabel(tr("Max. half-open connections:"), tcpGroup));
    m_maxHalfOpenSpin = new QSpinBox(tcpGroup);
    m_maxHalfOpenSpin->setRange(1, 100);
    tcpRow2->addWidget(m_maxHalfOpenSpin);
    tcpRow2->addStretch();
    tcpLayout->addLayout(tcpRow2);

    auto* tcpRow3 = new QHBoxLayout;
    tcpRow3->addWidget(new QLabel(tr("Server connection refresh interval [min.]:"), tcpGroup));
    m_serverKeepAliveSpin = new QSpinBox(tcpGroup);
    m_serverKeepAliveSpin->setRange(0, 60);
    m_serverKeepAliveSpin->setSpecialValueText(tr("Disabled"));
    tcpRow3->addWidget(m_serverKeepAliveSpin);
    tcpRow3->addStretch();
    tcpLayout->addLayout(tcpRow3);

    auto* tcpRow4 = new QHBoxLayout;
    tcpRow4->addWidget(new QLabel(tr("Max. firewalled Kad nodes served as buddy:"), tcpGroup));
    m_maxServedBuddiesSpin = new QSpinBox(tcpGroup);
    m_maxServedBuddiesSpin->setRange(0, Preferences::kMaxServedBuddiesLimit);
    m_maxServedBuddiesSpin->setSpecialValueText(tr("Auto"));
    m_maxServedBuddiesSpin->setToolTip(
        tr("While your ports are open, eMule relays callback requests for this many "
           "firewalled Kad nodes. Each one uses a connection, so at most a tenth of "
           "\"Max. connections\" is served.\n"
           "Auto follows the upload capacity: 4 below 4 Mbit/s, 8 below 20 Mbit/s, "
           "16 below 100 Mbit/s, 32 below 500 Mbit/s, 64 below 1 Gbit/s, else 128."));
    tcpRow4->addWidget(m_maxServedBuddiesSpin);
    tcpRow4->addStretch();
    tcpLayout->addLayout(tcpRow4);

    // MorphXT IDS_CRYPTTCPPADDINGLENGTH: YAML only (cryptTCPPaddingLength)

    scrollLayout->addWidget(tcpGroup);

    // --- Search methods offered on the Search page ---
    auto* searchGroup = new QGroupBox(tr("Methods shown on the Search page"), scrollWidget);
    searchGroup->setToolTip(tr("Methods of a network that is switched off stay hidden."));
    auto* searchLayout = new QGridLayout(searchGroup);
    searchLayout->setContentsMargins(20, 4, 4, 4);
    for (const SearchMethodEntry& e : searchMethodEntries()) {
        auto* check = new QCheckBox(e.text, searchGroup);
        const int id = static_cast<int>(e.type);
        check->setObjectName(QStringLiteral("searchMethod%1").arg(id));
        check->setChecked(true);
        const int n = static_cast<int>(m_searchMethodChecks.size());
        searchLayout->addWidget(check, n / 2, n % 2);
        m_searchMethodChecks.append({id, check});
        // one has to stay
        connect(check, &QCheckBox::clicked, this, [this, check] {
            if (std::ranges::none_of(m_searchMethodChecks, [](const auto& c) { return c.second->isChecked(); }))
                check->setChecked(true);
        });
    }
    searchLayout->setColumnStretch(1, 1);
    scrollLayout->addWidget(searchGroup);

    // --- Ungrouped checkboxes ---
    m_useCreditSystemCheck = new QCheckBox(tr("Use credit system (reward uploaders)"), scrollWidget);
    scrollLayout->addWidget(m_useCreditSystemCheck);

    m_rememberUploadQueueCheck = new QCheckBox(
        tr("Remember the upload queue between restarts"), scrollWidget);
    m_rememberUploadQueueCheck->setToolTip(
        tr("Stores the longest-waiting clients in your upload queue and puts them back, with "
           "the places they had earned, when eMule starts again. They are not contacted on "
           "startup — they simply wait their turn as usual.\n\n"
           "Also keeps which files automatic PowerShare is on for."));
    scrollLayout->addWidget(m_rememberUploadQueueCheck);

    m_filterLANIPsCheck = new QCheckBox(tr("Filter server and client LAN IPs"), scrollWidget);
    scrollLayout->addWidget(m_filterLANIPsCheck);

    m_a4afSaveCpuCheck = new QCheckBox(tr("Disable A4AF checks to save CPU"), scrollWidget);
    scrollLayout->addWidget(m_a4afSaveCpuCheck);

    m_disableEd2kCheck = new QCheckBox(tr("Disable eD2K (not recommended)"), scrollWidget);
    m_disableEd2kCheck->setToolTip(
        tr("Closes the eD2K TCP port and drops every eD2K packet, never connects to eD2K "
           "servers, Kad or eD2K peers and closes all open eD2K connections. The UDP port "
           "stays open only when ed3k uses the same port. ed3k, BitTorrent and Usenet keep "
           "working."));
    scrollLayout->addWidget(m_disableEd2kCheck);

    m_disableArchPreviewCheck = new QCheckBox(
        tr("Disable automatic archive preview start in file details"), scrollWidget);
    scrollLayout->addWidget(m_disableArchPreviewCheck);

    auto* hostnameRow = new QHBoxLayout;
    hostnameRow->addWidget(new QLabel(tr("Host name for own eD2K links:"), scrollWidget));
    m_ed2kHostnameEdit = new QLineEdit(scrollWidget);
    m_ed2kHostnameEdit->setToolTip(tr("A DNS name or an IPv6 literal"));
    hostnameRow->addWidget(m_ed2kHostnameEdit);
    hostnameRow->addStretch();
    scrollLayout->addLayout(hostnameRow);

    m_ed2kLinkAdvertiseIPv6Check = new QCheckBox(
        tr("Add own IPv6 address to eD2K links"), scrollWidget);
    m_ed2kLinkAdvertiseIPv6Check->setToolTip(
        tr("Only when a public IPv6 address is confirmed. Legacy clients ignore it."));
    scrollLayout->addWidget(m_ed2kLinkAdvertiseIPv6Check);

#ifdef Q_OS_WIN
    m_sparsePartFilesCheck = new QCheckBox(
        tr("Create new part files as 'sparse' (NTFS only)"), scrollWidget);
    scrollLayout->addWidget(m_sparsePartFilesCheck);
#endif

    m_allocFullFileCheck = new QCheckBox(
        tr("Allocate full file size for non-sparse part files"), scrollWidget);
    scrollLayout->addWidget(m_allocFullFileCheck);

    // --- Check disk space ---
    m_checkDiskspaceCheck = new QCheckBox(tr("Check disk space"), scrollWidget);
    scrollLayout->addWidget(m_checkDiskspaceCheck);

    auto* diskSpaceRow = new QHBoxLayout;
    diskSpaceRow->setContentsMargins(20, 0, 0, 0);
    m_minFreeDiskSpaceSpin = new QSpinBox(scrollWidget);
    m_minFreeDiskSpaceSpin->setRange(0, 999999);
    diskSpaceRow->addWidget(new QLabel(tr("Min. free disk space [MB]:"), scrollWidget));
    diskSpaceRow->addWidget(m_minFreeDiskSpaceSpin);
    diskSpaceRow->addStretch();
    scrollLayout->addLayout(diskSpaceRow);

    // --- Disk load of hashing: share of the time a disk may be kept busy ---
    auto* hashLoadRow = new QHBoxLayout;
    hashLoadRow->addWidget(new QLabel(tr("Max. disk load while hashing:"), scrollWidget));
    m_hashingDiskLoadSpin = new QSpinBox(scrollWidget);
    m_hashingDiskLoadSpin->setRange(10, 100);
    m_hashingDiskLoadSpin->setSingleStep(5);
    m_hashingDiskLoadSpin->setSuffix(QStringLiteral(" %"));
    m_hashingDiskLoadSpin->setToolTip(
        tr("Hashing pauses between reads so the disk stays responsive. 100 % means no limit."));
    hashLoadRow->addWidget(m_hashingDiskLoadSpin);
    hashLoadRow->addStretch();
    scrollLayout->addLayout(hashLoadRow);

    // --- Safe .met/.dat file writing ---
    auto* commitGroup = new QGroupBox(tr("Safe .met/.dat file writing"), scrollWidget);
    auto* commitLayout = new QVBoxLayout(commitGroup);
    commitLayout->setContentsMargins(20, 4, 4, 4);
    m_commitFilesGroup = new QButtonGroup(this);
    auto* commitNever = new QRadioButton(tr("Never"), commitGroup);
    auto* commitShutdown = new QRadioButton(tr("On shutdown"), commitGroup);
    auto* commitAlways = new QRadioButton(tr("Always"), commitGroup);
    m_commitFilesGroup->addButton(commitNever, 0);
    m_commitFilesGroup->addButton(commitShutdown, 1);
    m_commitFilesGroup->addButton(commitAlways, 2);
    commitLayout->addWidget(commitNever);
    commitLayout->addWidget(commitShutdown);
    commitLayout->addWidget(commitAlways);
    scrollLayout->addWidget(commitGroup);

    auto* metaGroup = new QGroupBox(tr("Extract meta data"), scrollWidget);
    auto* metaLayout = new QVBoxLayout(metaGroup);
    metaLayout->setContentsMargins(20, 4, 4, 4);
    m_extractMetaDataGroup = new QButtonGroup(this);
    auto* metaNever = new QRadioButton(tr("Never"), metaGroup);
    auto* metaLibrary = new QRadioButton(tr("MediaInfo Library"), metaGroup);
    m_extractMetaDataGroup->addButton(metaNever, 0);
    m_extractMetaDataGroup->addButton(metaLibrary, 1);
    metaLayout->addWidget(metaNever);
    metaLayout->addWidget(metaLibrary);
    scrollLayout->addWidget(metaGroup);

#ifdef Q_OS_WIN
    m_resolveShellLinksCheck = new QCheckBox(
        tr("Resolve shell links in shared directories"), scrollWidget);
    scrollLayout->addWidget(m_resolveShellLinksCheck);
#endif

    // --- Save log to disk ---
    // One switch per process: the daemon and the GUI write their own set of files
    // (<name>.log plus _Verbose, _Kad, _Usenet, _Ed3k, _Ed3kKad and _Leecher) in the config
    // directory, so a line can always be traced back to the process that emitted
    // it. Kad gets a file of its own because it would otherwise swamp the verbose
    // log — the same reason it has its own tab.
    m_logToDiskCoreCheck = new QCheckBox(tr("Write eMule core logs to disk"), scrollWidget);
    scrollLayout->addWidget(m_logToDiskCoreCheck);

    m_logToDiskGuiCheck = new QCheckBox(tr("Write eMule GUI logs to disk"), scrollWidget);
    scrollLayout->addWidget(m_logToDiskGuiCheck);

    // --- Verbose group ---
    auto* verboseGroup = new QGroupBox(tr("Verbose (additional program feedback)"), scrollWidget);
    auto* verboseLayout = new QVBoxLayout(verboseGroup);
    verboseLayout->setContentsMargins(20, 4, 4, 4);

    m_verboseCheck = new QCheckBox(tr("Enabled"), verboseGroup);
    verboseLayout->addWidget(m_verboseCheck);


    m_logSourceExchangeCheck = new QCheckBox(
        tr("Log client source exchange and server source queries/answers"), verboseGroup);
    verboseLayout->addWidget(m_logSourceExchangeCheck);

    // Independent of the "Enabled" master above: routes to the Verbose tab via a
    // dedicated log category, so it can diagnose a connect without the full firehose.
    m_serverVerboseCheck = new QCheckBox(
        tr("Log server connection && search details (TCP/UDP handshake)"), verboseGroup);
    verboseLayout->addWidget(m_serverVerboseCheck);

    // Independent too: each feeds its own Verbose tab, shown while that network is on
    m_btVerboseCheck = new QCheckBox(tr("Log BitTorrent details (Torrent Verbose tab)"), verboseGroup);
    m_btVerboseCheck->setToolTip(tr("libtorrent's DHT, IP filter and performance notes. "
                                    "The tab shows while BitTorrent is on."));
    verboseLayout->addWidget(m_btVerboseCheck);
    // extended control: needs Torrent Verbose, indented below it
    m_btPeerConnectCheck = new QCheckBox(tr("Log torrent peer connect failures and disconnects"), verboseGroup);
    m_btPeerConnectCheck->setToolTip(tr("Why peers do not connect: timeout, refused, no route. "
                                        "Many lines on busy torrents."));
    m_btPeerConnectCheck->setEnabled(false);
    m_btPeerConnectCheck->setVisible(thePrefs.showExtControls());
    connect(m_btVerboseCheck, &QCheckBox::toggled, m_btPeerConnectCheck, &QWidget::setEnabled);
    auto* peerConnectRow = new QHBoxLayout;
    peerConnectRow->setContentsMargins(20, 0, 0, 0);
    peerConnectRow->addWidget(m_btPeerConnectCheck);
    verboseLayout->addLayout(peerConnectRow);
    m_hosterVerboseCheck = new QCheckBox(tr("Log hoster resolver details (Hoster Verbose tab)"), verboseGroup);
    m_hosterVerboseCheck->setToolTip(tr("Requests to and answers from the hoster resolver. "
                                        "The tab shows while hoster downloads are on."));
    verboseLayout->addWidget(m_hosterVerboseCheck);
    m_ed3kVerboseCheck = new QCheckBox(tr("Log ed3k node details (ed3k Verbose tab)"), verboseGroup);
    m_ed3kVerboseCheck->setToolTip(tr("The ed3k node's debug output. The tab shows while ed3k is on."));
    verboseLayout->addWidget(m_ed3kVerboseCheck);
    m_usenetVerboseCheck = new QCheckBox(tr("Log Usenet details (Usenet tab)"), verboseGroup);
    m_usenetVerboseCheck->setToolTip(tr("Worker, rate share and connection details of the Usenet engine."));
    verboseLayout->addWidget(m_usenetVerboseCheck);
    m_sharedFilesVerboseCheck = new QCheckBox(tr("Log hashing and duplicates of shared files"), verboseGroup);
    m_sharedFilesVerboseCheck->setToolTip(tr("A line for each file hashed and each duplicate not shared, "
                                             "in the Verbose tab."));
    verboseLayout->addWidget(m_sharedFilesVerboseCheck);
    m_ussVerboseCheck = new QCheckBox(tr("Log Upload SpeedSense details"), verboseGroup);
    m_ussVerboseCheck->setToolTip(tr("Host collection, route trace and every ping of Upload SpeedSense, "
                                     "in the Verbose tab. Explains a status stuck at \"Preparing...\"."));
    verboseLayout->addWidget(m_ussVerboseCheck);

    m_logBannedClientsCheck = new QCheckBox(tr("Log banned clients"), verboseGroup);
    verboseLayout->addWidget(m_logBannedClientsCheck);

    m_logRatingDescCheck = new QCheckBox(
        tr("Log received file descriptions and ratings"), verboseGroup);
    verboseLayout->addWidget(m_logRatingDescCheck);

    m_logSecureIdentCheck = new QCheckBox(tr("Log secure ident"), verboseGroup);
    verboseLayout->addWidget(m_logSecureIdentCheck);

    m_logFilteredIPsCheck = new QCheckBox(
        tr("Log filtered and/or ignored IPs"), verboseGroup);
    verboseLayout->addWidget(m_logFilteredIPsCheck);

    m_logFileSavingCheck = new QCheckBox(tr("Log file save actions"), verboseGroup);
    verboseLayout->addWidget(m_logFileSavingCheck);

    m_logA4AFCheck = new QCheckBox(tr("Log A4AF actions"), verboseGroup);
    verboseLayout->addWidget(m_logA4AFCheck);

    m_logUlDlEventsCheck = new QCheckBox(tr("Log upload/download events"), verboseGroup);
    verboseLayout->addWidget(m_logUlDlEventsCheck);

    m_logRawSocketPacketsCheck = new QCheckBox(tr("Log raw socket packets"), verboseGroup);
    verboseLayout->addWidget(m_logRawSocketPacketsCheck);

    m_logMemoryUsageCheck = new QCheckBox(tr("Log memory usage"), verboseGroup);
    m_logMemoryUsageCheck->setToolTip(tr("Every 10 minutes the core writes to the verbose log what its memory is used for. "
                                         "Helps to find out why it uses a lot."));
    verboseLayout->addWidget(m_logMemoryUsageCheck);

    m_logWebServerCheck = new QCheckBox(tr("Log web server requests"), verboseGroup);
    verboseLayout->addWidget(m_logWebServerCheck);

    m_logPublicIPCheck = new QCheckBox(tr("Log public IP address on startup"), verboseGroup);
    verboseLayout->addWidget(m_logPublicIPCheck);

    // Not verbose: these warnings go to the normal log. Off = downloads only.
    m_logFakeCheckSharedCheck = new QCheckBox(
        tr("Log fake-file header warnings for shared files too"), verboseGroup);
    m_logFakeCheckSharedCheck->setToolTip(
        tr("Downloads are always checked and logged. Shared files are checked again at every start."));
    verboseLayout->addWidget(m_logFakeCheckSharedCheck);

    m_showUsenetLogCheck = new QCheckBox(tr("Show Usenet log tab"), verboseGroup);
    verboseLayout->addWidget(m_showUsenetLogCheck);

    m_enableIpcLogCheck = new QCheckBox(tr("Enable IPC log tab"), verboseGroup);
    verboseLayout->addWidget(m_enableIpcLogCheck);

    m_startCoreWithConsoleCheck = new QCheckBox(tr("Start core with console (debug)"), verboseGroup);
    verboseLayout->addWidget(m_startCoreWithConsoleCheck);

    scrollLayout->addWidget(verboseGroup);

    // --- Upload SpeedSense group ---
    auto* ussGroup = new QGroupBox(tr("Upload SpeedSense (not recommended)"), scrollWidget);
    auto* ussLayout = new QVBoxLayout(ussGroup);
    ussLayout->setContentsMargins(20, 4, 4, 4);

    m_dynUpEnabledCheck = new QCheckBox(tr("Find best upload limit automatically"), ussGroup);
    ussLayout->addWidget(m_dynUpEnabledCheck);

    // MFC IDS_DYNUP_MINUPLOAD, first under the switch (PPgTweaks.cpp:263)
    auto* minUploadRow = new QHBoxLayout;
    minUploadRow->addWidget(new QLabel(tr("Lowest allowed upload speed:"), ussGroup));
    m_dynUpMinUploadSpin = new QSpinBox(ussGroup);
    m_dynUpMinUploadSpin->setObjectName(QStringLiteral("dynUpMinUpload"));
    m_dynUpMinUploadSpin->setRange(1, 1000000);
    m_dynUpMinUploadSpin->setSuffix(tr(" KB/s"));
    minUploadRow->addWidget(m_dynUpMinUploadSpin);
    minUploadRow->addStretch();
    ussLayout->addLayout(minUploadRow);

    auto* pingTolRow = new QHBoxLayout;
    pingTolRow->addWidget(new QLabel(tr("Ping tolerance (% of lowest ping):"), ussGroup));
    m_dynUpPingToleranceSpin = new QSpinBox(ussGroup);
    m_dynUpPingToleranceSpin->setRange(100, 5000);
    m_dynUpPingToleranceSpin->setSuffix(QStringLiteral("%"));
    pingTolRow->addWidget(m_dynUpPingToleranceSpin);
    pingTolRow->addStretch();
    ussLayout->addLayout(pingTolRow);

    auto* pingTolMsRow = new QHBoxLayout;
    pingTolMsRow->addWidget(new QLabel(tr("Ping tolerance (ms):"), ussGroup));
    m_dynUpPingToleranceMsSpin = new QSpinBox(ussGroup);
    m_dynUpPingToleranceMsSpin->setRange(1, 5000);
    m_dynUpPingToleranceMsSpin->setSuffix(tr(" ms"));
    pingTolMsRow->addWidget(m_dynUpPingToleranceMsSpin);
    pingTolMsRow->addStretch();
    ussLayout->addLayout(pingTolMsRow);

    auto* methodRow = new QHBoxLayout;
    methodRow->addWidget(new QLabel(tr("Method for ping tolerance:"), ussGroup));
    m_dynUpRadioPercent = new QRadioButton(tr("Percent (%)"), ussGroup);
    m_dynUpRadioMs = new QRadioButton(tr("Milliseconds (ms)"), ussGroup);
    methodRow->addWidget(m_dynUpRadioPercent);
    methodRow->addWidget(m_dynUpRadioMs);
    methodRow->addStretch();
    ussLayout->addLayout(methodRow);

    auto* goingUpRow = new QHBoxLayout;
    goingUpRow->addWidget(new QLabel(tr("Going up slowness:"), ussGroup));
    m_dynUpGoingUpSpin = new QSpinBox(ussGroup);
    m_dynUpGoingUpSpin->setRange(1, 100000);
    goingUpRow->addWidget(m_dynUpGoingUpSpin);
    goingUpRow->addStretch();
    ussLayout->addLayout(goingUpRow);

    auto* goingDownRow = new QHBoxLayout;
    goingDownRow->addWidget(new QLabel(tr("Going down slowness:"), ussGroup));
    m_dynUpGoingDownSpin = new QSpinBox(ussGroup);
    m_dynUpGoingDownSpin->setRange(1, 100000);
    goingDownRow->addWidget(m_dynUpGoingDownSpin);
    goingDownRow->addStretch();
    ussLayout->addLayout(goingDownRow);

    auto* numPingsRow = new QHBoxLayout;
    numPingsRow->addWidget(new QLabel(tr("Max number of pings for average:"), ussGroup));
    m_dynUpNumPingsSpin = new QSpinBox(ussGroup);
    m_dynUpNumPingsSpin->setRange(1, 100);
    numPingsRow->addWidget(m_dynUpNumPingsSpin);
    numPingsRow->addStretch();
    ussLayout->addLayout(numPingsRow);

    // Enable/disable child controls based on USS checkbox
    auto updateUssControls = [this](bool on) {
        m_dynUpMinUploadSpin->setEnabled(on);
        m_dynUpPingToleranceSpin->setEnabled(on);
        m_dynUpPingToleranceMsSpin->setEnabled(on);
        m_dynUpRadioPercent->setEnabled(on);
        m_dynUpRadioMs->setEnabled(on);
        m_dynUpGoingUpSpin->setEnabled(on);
        m_dynUpGoingDownSpin->setEnabled(on);
        m_dynUpNumPingsSpin->setEnabled(on);
    };
    connect(m_dynUpEnabledCheck, &QCheckBox::toggled, this, updateUssControls);

    scrollLayout->addWidget(ussGroup);

    // --- UPnP group ---
    auto* upnpGroup = new QGroupBox(tr("UPnP"), scrollWidget);
    auto* upnpLayout = new QVBoxLayout(upnpGroup);
    upnpLayout->setContentsMargins(20, 4, 4, 4);

    m_closeUPnPCheck = new QCheckBox(tr("Remove UPnP port forwarding on exit"), upnpGroup);
    upnpLayout->addWidget(m_closeUPnPCheck);

    // The old "Skip WAN IP/PPP setup" checkboxes are gone: miniupnpc picks the
    // WANIPConnection vs WANPPPConnection service itself, so nothing could
    // honour them and nothing in core ever read them.
    m_portMapPcpCheck = new QCheckBox(tr("PCP (RFC 6887) — preferred, supports IPv6"), upnpGroup);
    upnpLayout->addWidget(m_portMapPcpCheck);

    m_portMapNatPmpCheck = new QCheckBox(tr("NAT-PMP (RFC 6886) — IPv4 only"), upnpGroup);
    upnpLayout->addWidget(m_portMapNatPmpCheck);

    m_portMapUPnPCheck = new QCheckBox(tr("UPnP IGD — fallback"), upnpGroup);
    upnpLayout->addWidget(m_portMapUPnPCheck);

    m_portMapIPv6Check = new QCheckBox(tr("Open IPv6 firewall pinholes"), upnpGroup);
    upnpLayout->addWidget(m_portMapIPv6Check);

    auto* leaseRow = new QHBoxLayout();
    leaseRow->addWidget(new QLabel(tr("Requested lease:"), upnpGroup));
    m_portMapLeaseSpin = new QSpinBox(upnpGroup);
    m_portMapLeaseSpin->setRange(120, 86400);
    m_portMapLeaseSpin->setSingleStep(60);
    m_portMapLeaseSpin->setSuffix(tr(" s"));
    leaseRow->addWidget(m_portMapLeaseSpin);
    leaseRow->addStretch();
    upnpLayout->addLayout(leaseRow);

    scrollLayout->addWidget(upnpGroup);

#ifdef Q_OS_WIN
    // --- Sharing eMule with other computer users ---
    auto* multiUserGroup = new QGroupBox(
        tr("Sharing eMule with other computer users"), scrollWidget);
    auto* muLayout = new QVBoxLayout(multiUserGroup);
    muLayout->setContentsMargins(20, 4, 4, 4);
    m_multiUserSharingGroup = new QButtonGroup(this);
    auto* muPerUser = new QRadioButton(
        tr("Each user has its own configuration and downloads"), multiUserGroup);
    auto* muShared = new QRadioButton(
        tr("Everyone has the same configuration and downloads"), multiUserGroup);
    auto* muProgDir = new QRadioButton(
        tr("Store config and downloads in the program directory"), multiUserGroup);
    m_multiUserSharingGroup->addButton(muPerUser, 0);
    m_multiUserSharingGroup->addButton(muShared, 1);
    m_multiUserSharingGroup->addButton(muProgDir, 2);
    muLayout->addWidget(muPerUser);
    muLayout->addWidget(muShared);
    muLayout->addWidget(muProgDir);
    scrollLayout->addWidget(multiUserGroup);
#endif

    scrollLayout->addStretch();
    outerLayout->addWidget(scrollArea, 1);

    // --- Bottom fixed area: File buffer size slider ---
    auto* bufferRow = new QHBoxLayout;
    m_fileBufferLabel = new QLabel(page);
    bufferRow->addWidget(m_fileBufferLabel);
    bufferRow->addStretch();
    outerLayout->addLayout(bufferRow);

    m_fileBufferSlider = new QSlider(Qt::Horizontal, page);
    // Range: 16 KB to 64 MB, step 16 KB → slider values 1..4096
    m_fileBufferSlider->setRange(1, 4096);
    m_fileBufferSlider->setTickPosition(QSlider::TicksBelow);
    m_fileBufferSlider->setTickInterval(256);
    outerLayout->addWidget(m_fileBufferSlider);

    connect(m_fileBufferSlider, &QSlider::valueChanged, this, [this](int v) {
        auto bytes = static_cast<uint32>(v) * 16384u;
        m_fileBufferLabel->setText(
            tr("File buffer size: %1 MB").arg(
                static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 2));
    });

    // --- Queue size slider ---
    auto* queueRow = new QHBoxLayout;
    m_queueSizeLabel = new QLabel(page);
    queueRow->addWidget(m_queueSizeLabel);
    queueRow->addStretch();
    outerLayout->addLayout(queueRow);

    m_queueSizeSlider = new QSlider(Qt::Horizontal, page);
    // ×100: 2000 to 50000, the core's range. MFC stops at 10000 (PPgTweaks.cpp:497),
    // which would silently lower a larger stored value on the next OK.
    m_queueSizeSlider->setRange(20, 500);
    m_queueSizeSlider->setTickPosition(QSlider::TicksBelow);
    m_queueSizeSlider->setTickInterval(50);
    outerLayout->addWidget(m_queueSizeSlider);

    connect(m_queueSizeSlider, &QSlider::valueChanged, this, [this](int v) {
        auto size = static_cast<uint32>(v) * 100u;
        m_queueSizeLabel->setText(
            tr("Queue size: %1").arg(QLocale().toString(size)));
    });

    // --- preferences.yml: edited by hand while the core runs ---
    auto* prefsFileRow = new QHBoxLayout;
    m_openPrefsFileBtn = new QPushButton(tr("Open preferences.yml"), page);
    m_openPrefsFileBtn->setToolTip(tr("Edit the core's preferences file, also on a remote core; Save reloads it"));
    m_reloadPrefsFileBtn = new QPushButton(tr("Reload Preferences File"), page);
    m_reloadPrefsFileBtn->setToolTip(
        tr("Have the core read preferences.yml again and use the changed values without a restart"));
    prefsFileRow->addWidget(m_openPrefsFileBtn);
    prefsFileRow->addWidget(m_reloadPrefsFileBtn);
    prefsFileRow->addStretch();
    outerLayout->addLayout(prefsFileRow);
    connect(m_openPrefsFileBtn, &QPushButton::clicked, this, &OptionsDialog::openPreferencesFile);
    connect(m_reloadPrefsFileBtn, &QPushButton::clicked, this, &OptionsDialog::reloadPreferencesFile);

    // --- Enable/disable logic ---
    // Verbose sub-controls depend on verbose checkbox
    connect(m_verboseCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_logSourceExchangeCheck->setEnabled(on);
        m_logBannedClientsCheck->setEnabled(on);
        m_logRatingDescCheck->setEnabled(on);
        m_logSecureIdentCheck->setEnabled(on);
        m_logFilteredIPsCheck->setEnabled(on);
        m_logFileSavingCheck->setEnabled(on);
        m_logA4AFCheck->setEnabled(on);
        m_logUlDlEventsCheck->setEnabled(on);
        m_logRawSocketPacketsCheck->setEnabled(on);
        m_logMemoryUsageCheck->setEnabled(on);
        m_logWebServerCheck->setEnabled(on);
    });

    // Min free disk space depends on check disk space
    connect(m_checkDiskspaceCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_minFreeDiskSpaceSpin->setEnabled(on);
    });

    return page;
}

// ---------------------------------------------------------------------------
// Scheduler page — matches MFC "Options Scheduler.png"
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createSchedulerPage()
{
    auto* page = new QWidget(this);
    auto* mainLayout = new QVBoxLayout(page);

    // Top: Enabled checkbox
    m_schedEnabledCheck = new QCheckBox(tr("Enabled"), page);
    mainLayout->addWidget(m_schedEnabledCheck);

    // Buttons row: Remove + New (right-aligned)
    auto* btnRow = new QHBoxLayout;
    btnRow->addStretch();
    m_schedRemoveBtn = new QPushButton(tr("Remove"), page);
    m_schedNewBtn = new QPushButton(tr("New"), page);
    m_schedNewBtn->setObjectName(QStringLiteral("schedNew"));
    btnRow->addWidget(m_schedRemoveBtn);
    btnRow->addWidget(m_schedNewBtn);
    mainLayout->addLayout(btnRow);

    // Schedule table: Title | Days | Start Time
    auto* schedTable = new ListTreeWidget(page);
    m_schedTable = schedTable;
    m_schedTable->setObjectName(QStringLiteral("schedTable"));
    m_schedTable->setHeaderLabels({tr("Title"), tr("Days"), tr("Start Time")});
    m_schedTable->setRootIsDecorated(false);
    m_schedTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_schedTable->setColumnCount(3);
    m_schedTable->header()->setStretchLastSection(true);
    schedTable->bindColumns(QStringLiteral("optionsScheduler"), {200, 180, 100});
    giveListRoom(m_schedTable, 5, ListGrowth::Capped);
    mainLayout->addWidget(m_schedTable);

    // Details group box
    auto* detailsGroup = new QGroupBox(tr("Details"), page);
    auto* detailsLayout = new QVBoxLayout(detailsGroup);

    // Entry enabled checkbox
    m_schedEntryEnabledCheck = new QCheckBox(tr("Enabled"), detailsGroup);
    detailsLayout->addWidget(m_schedEntryEnabledCheck);

    // Title
    auto* titleRow = new QHBoxLayout;
    titleRow->addWidget(new QLabel(tr("Title"), detailsGroup));
    m_schedTitleEdit = new QLineEdit(detailsGroup);
    titleRow->addWidget(m_schedTitleEdit);
    detailsLayout->addLayout(titleRow);

    // Time row: Day combo + start time - end time + "No end time"
    auto* timeRow = new QHBoxLayout;
    timeRow->addWidget(new QLabel(tr("Time"), detailsGroup));
    m_schedDayCombo = new QComboBox(detailsGroup);
    m_schedDayCombo->addItems({
        tr("Daily"), tr("Monday"), tr("Tuesday"), tr("Wednesday"),
        tr("Thursday"), tr("Friday"), tr("Saturday"), tr("Sunday"),
        tr("Mon-Fri"), tr("Mon-Sat"), tr("Sat-Sun")
    });
    timeRow->addWidget(m_schedDayCombo);
    detailsLayout->addLayout(timeRow);

    auto* timePickRow = new QHBoxLayout;
    timePickRow->addSpacing(40); // indent
    m_schedStartTime = new QTimeEdit(detailsGroup);
    m_schedStartTime->setDisplayFormat(QStringLiteral("HH:mm"));
    timePickRow->addWidget(m_schedStartTime);
    timePickRow->addWidget(new QLabel(QStringLiteral("-"), detailsGroup));
    m_schedEndTime = new QTimeEdit(detailsGroup);
    m_schedEndTime->setDisplayFormat(QStringLiteral("HH:mm"));
    timePickRow->addWidget(m_schedEndTime);
    m_schedNoEndTimeCheck = new QCheckBox(tr("No end time"), detailsGroup);
    timePickRow->addWidget(m_schedNoEndTimeCheck);
    timePickRow->addStretch();
    detailsLayout->addLayout(timePickRow);

    // Action group
    auto* actionGroup = new QGroupBox(tr("Action"), detailsGroup);
    auto* actionLayout = new QVBoxLayout(actionGroup);
    auto* schedActionsTable = new ListTreeWidget(actionGroup);
    m_schedActionsTable = schedActionsTable;
    m_schedActionsTable->setObjectName(QStringLiteral("schedActions"));
    m_schedActionsTable->setHeaderLabels({tr("Action"), tr("Value")});
    m_schedActionsTable->setRootIsDecorated(false);
    m_schedActionsTable->setColumnCount(2);
    m_schedActionsTable->setContextMenuPolicy(Qt::CustomContextMenu);
    m_schedActionsTable->header()->setStretchLastSection(true);
    schedActionsTable->bindColumns(QStringLiteral("optionsSchedulerActions"), {260, 160});
    giveListRoom(m_schedActionsTable, 4, ListGrowth::Capped);
    actionLayout->addWidget(m_schedActionsTable);
    detailsLayout->addWidget(actionGroup);

    // Apply button (right-aligned)
    auto* applyRow = new QHBoxLayout;
    applyRow->addStretch();
    m_schedApplyBtn = new QPushButton(tr("Apply"), detailsGroup);
    applyRow->addWidget(m_schedApplyBtn);
    detailsLayout->addLayout(applyRow);

    mainLayout->addWidget(detailsGroup);

    // Wire signals
    connect(m_schedTable, &QTreeWidget::currentItemChanged, this,
        [this](QTreeWidgetItem* current, QTreeWidgetItem*) {
            int idx = current ? m_schedTable->indexOfTopLevelItem(current) : -1;
            populateScheduleDetails(idx);
        });

    connect(m_schedNewBtn, &QPushButton::clicked, this, [this]() {
        SchedUiEntry entry;
        entry.title = tr("New Schedule");
        entry.enabled = true;
        auto now = QTime::currentTime();
        QDateTime dt = QDateTime::currentDateTime();
        dt.setTime(now);
        entry.startTime = dt.toSecsSinceEpoch();
        entry.endTime = entry.startTime;
        m_schedEntries.push_back(std::move(entry));
        refreshScheduleTable();
        m_schedTable->setCurrentItem(
            m_schedTable->topLevelItem(static_cast<int>(m_schedEntries.size()) - 1));
        markDirty();
    });

    connect(m_schedRemoveBtn, &QPushButton::clicked, this, [this]() {
        if (m_schedSelectedIndex >= 0
            && m_schedSelectedIndex < static_cast<int>(m_schedEntries.size())) {
            m_schedEntries.erase(m_schedEntries.begin() + m_schedSelectedIndex);
            refreshScheduleTable();
            m_schedSelectedIndex = -1;
            populateScheduleDetails(-1);
            markDirty();
        }
    });

    connect(m_schedApplyBtn, &QPushButton::clicked, this, [this]() {
        applyScheduleDetails();
        markDirty();
    });

    connect(m_schedNoEndTimeCheck, &QCheckBox::toggled, this, [this](bool checked) {
        m_schedEndTime->setEnabled(!checked);
    });

    connect(m_schedActionsTable, &QTreeWidget::customContextMenuRequested,
            this, &OptionsDialog::showScheduleActionsMenu);

    connect(m_schedEnabledCheck, &QCheckBox::toggled, this, &OptionsDialog::markDirty);

    return page;
}

// ---------------------------------------------------------------------------
// Scheduler helpers
// ---------------------------------------------------------------------------

void OptionsDialog::refreshScheduleTable()
{
    m_schedTable->clear();
    static const char* dayNames[] = {
        "Daily", "Monday", "Tuesday", "Wednesday", "Thursday",
        "Friday", "Saturday", "Sunday", "Mon-Fri", "Mon-Sat", "Sat-Sun"
    };

    for (const auto& entry : m_schedEntries) {
        auto* item = new QTreeWidgetItem(m_schedTable);
        item->setText(0, entry.title);
        int dayIdx = entry.day;
        item->setText(1, (dayIdx >= 0 && dayIdx <= 10) ? tr(dayNames[dayIdx]) : tr("Daily"));
        QDateTime dt = QDateTime::fromSecsSinceEpoch(entry.startTime);
        item->setText(2, dt.time().toString(QStringLiteral("HH:mm")));
    }
}

namespace {

// Scheduler actions. 1-7 MFC (same ids); 32+ ours, ids as core ScheduleAction.
enum class SchedValue { Rate, Count, Category, UsenetCategory, None };
enum class SchedGroup { Ed2k, Usenet, Bt };
struct SchedActionInfo {
    int id;
    const char* name;       // list column
    const char* menuText;   // in its network's submenu
    SchedValue value;
    SchedGroup group;
};
constexpr SchedActionInfo kSchedActions[] = {
    {1, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Upload Limit"), nullptr, SchedValue::Rate, SchedGroup::Ed2k},
    {2, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Download Limit"), nullptr, SchedValue::Rate, SchedGroup::Ed2k},
    {3, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Source Limit"), nullptr, SchedValue::Count, SchedGroup::Ed2k},
    {4, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Con/5sec Limit"), nullptr, SchedValue::Count, SchedGroup::Ed2k},
    {5, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Max Connections"), nullptr, SchedValue::Count, SchedGroup::Ed2k},
    {6, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Stop Category"), nullptr, SchedValue::Category, SchedGroup::Ed2k},
    {7, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Resume Category"), nullptr, SchedValue::Category, SchedGroup::Ed2k},
    {32, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Usenet: Pause"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Pause"), SchedValue::None, SchedGroup::Usenet},
    {33, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Usenet: Resume"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Resume"), SchedValue::None, SchedGroup::Usenet},
    {34, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Usenet: Download Limit"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Download Limit"), SchedValue::Rate, SchedGroup::Usenet},
    {35, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Usenet: Pause Category"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Pause Category"), SchedValue::UsenetCategory, SchedGroup::Usenet},
    {36, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Usenet: Resume Category"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Resume Category"), SchedValue::UsenetCategory, SchedGroup::Usenet},
    {37, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "BitTorrent: Pause"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Pause"), SchedValue::None, SchedGroup::Bt},
    {38, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "BitTorrent: Resume"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Resume"), SchedValue::None, SchedGroup::Bt},
    {39, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "BitTorrent: Download Limit"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Download Limit"), SchedValue::Rate, SchedGroup::Bt},
    {40, QT_TRANSLATE_NOOP("eMule::OptionsDialog", "BitTorrent: Upload Limit"),
     QT_TRANSLATE_NOOP("eMule::OptionsDialog", "Upload Limit"), SchedValue::Rate, SchedGroup::Bt},
};

const SchedActionInfo* schedActionInfo(int id)
{
    for (const SchedActionInfo& info : kSchedActions)
        if (info.id == id)
            return &info;
    return nullptr;
}

QString schedTr(const char* text)
{
    return QCoreApplication::translate("eMule::OptionsDialog", text);
}

} // namespace

void OptionsDialog::populateScheduleDetails(int index)
{
    m_schedSelectedIndex = index;
    bool valid = index >= 0 && index < static_cast<int>(m_schedEntries.size());

    m_schedEntryEnabledCheck->setEnabled(valid);
    m_schedTitleEdit->setEnabled(valid);
    m_schedDayCombo->setEnabled(valid);
    m_schedStartTime->setEnabled(valid);
    m_schedEndTime->setEnabled(valid);
    m_schedNoEndTimeCheck->setEnabled(valid);
    m_schedApplyBtn->setEnabled(valid);

    if (!valid) {
        m_schedEntryEnabledCheck->setChecked(false);
        m_schedTitleEdit->clear();
        m_schedDayCombo->setCurrentIndex(0);
        m_schedActionsTable->clear();
        return;
    }

    const auto& entry = m_schedEntries[static_cast<size_t>(index)];
    m_schedEntryEnabledCheck->setChecked(entry.enabled);
    m_schedTitleEdit->setText(entry.title);
    m_schedDayCombo->setCurrentIndex(std::clamp(entry.day, 0, 10));

    QDateTime startDt = QDateTime::fromSecsSinceEpoch(entry.startTime);
    m_schedStartTime->setTime(startDt.time());

    bool noEnd = (entry.endTime == 0 || entry.endTime == entry.startTime);
    m_schedNoEndTimeCheck->setChecked(noEnd);
    m_schedEndTime->setEnabled(!noEnd);
    if (!noEnd) {
        QDateTime endDt = QDateTime::fromSecsSinceEpoch(entry.endTime);
        m_schedEndTime->setTime(endDt.time());
    } else {
        m_schedEndTime->setTime(startDt.time());
    }

    // Populate actions
    m_schedActionsTable->clear();
    for (const auto& act : entry.actions) {
        const SchedActionInfo* info = schedActionInfo(act.type);
        if (!info)
            continue;
        auto* item = new QTreeWidgetItem(m_schedActionsTable);
        item->setText(0, schedTr(info->name));
        item->setText(1, act.value);
        item->setData(0, Qt::UserRole, act.type);
    }
}

void OptionsDialog::applyScheduleDetails()
{
    if (m_schedSelectedIndex < 0
        || m_schedSelectedIndex >= static_cast<int>(m_schedEntries.size()))
        return;

    auto& entry = m_schedEntries[static_cast<size_t>(m_schedSelectedIndex)];
    entry.enabled = m_schedEntryEnabledCheck->isChecked();
    entry.title = m_schedTitleEdit->text();
    entry.day = m_schedDayCombo->currentIndex();

    // Build start/end times: use today's date as base, set time from pickers
    QDateTime baseDt = QDateTime::currentDateTime();
    baseDt.setTime(m_schedStartTime->time());
    entry.startTime = baseDt.toSecsSinceEpoch();

    if (m_schedNoEndTimeCheck->isChecked()) {
        entry.endTime = 0;
    } else {
        QDateTime endDt = QDateTime::currentDateTime();
        endDt.setTime(m_schedEndTime->time());
        entry.endTime = endDt.toSecsSinceEpoch();
    }

    storeScheduleActions();

    refreshScheduleTable();
    m_schedTable->setCurrentItem(m_schedTable->topLevelItem(m_schedSelectedIndex));
}

void OptionsDialog::storeScheduleActions()
{
    if (m_schedSelectedIndex < 0
        || m_schedSelectedIndex >= static_cast<int>(m_schedEntries.size()))
        return;

    auto& actions = m_schedEntries[static_cast<size_t>(m_schedSelectedIndex)].actions;
    actions.clear();
    for (int i = 0; i < m_schedActionsTable->topLevelItemCount(); ++i) {
        auto* item = m_schedActionsTable->topLevelItem(i);
        actions.push_back({.type = item->data(0, Qt::UserRole).toInt(), .value = item->text(1)});
    }
}

void OptionsDialog::scheduleActionsEdited()
{
    // Action edits stick right away, so switching schedules or OK keeps them (#3)
    storeScheduleActions();
    markDirty();
}

bool OptionsDialog::promptScheduleValue(int action, const QString& label, QString& value)
{
    // MFC PPgScheduler.cpp:401-410
    const SchedActionInfo* info = schedActionInfo(action);
    const bool rate = info && info->value == SchedValue::Rate;
    const QString prompt = rate
        ? tr("Enter the datarate limit: (%1, KB/s)").arg(label)
        : tr("Please enter the new value: (%1)").arg(label);
    bool ok = false;
    const QString entered = QInputDialog::getText(this, tr("Configure Action"), prompt,
                                                  QLineEdit::Normal, value, &ok);
    if (ok)
        value = entered;
    return ok;
}

void OptionsDialog::showScheduleActionsMenu(const QPoint& pos)
{
    // MFC CPPgScheduler::OnNmRClickActionlist / OnCommand (PPgScheduler.cpp:340-415)
    constexpr int kMaxActions = 16;          // what a schedule entry holds
    QMenu menu;

    // Add submenu: MFC's actions, then one submenu per other network
    auto* addMenu = menu.addMenu(tr("Add"));
    addMenu->setEnabled(m_schedActionsTable->topLevelItemCount() < kMaxActions);
    addMenu->addSeparator();   // placeholder order: eD2K actions go above it
    QMenu* usenetMenu = nullptr;
    QMenu* btMenu = nullptr;
    QAction* separator = addMenu->actions().constFirst();
    for (const SchedActionInfo& info : kSchedActions) {
        QMenu* target = addMenu;
        if (info.group == SchedGroup::Usenet)
            target = usenetMenu ? usenetMenu : (usenetMenu = addMenu->addMenu(tr("Usenet")));
        else if (info.group == SchedGroup::Bt)
            target = btMenu ? btMenu : (btMenu = addMenu->addMenu(tr("BitTorrent")));
        const QString text = schedTr(info.menuText ? info.menuText : info.name);
        auto* act = new QAction(text, target);
        connect(act, &QAction::triggered, this, [this, &info]() {
            // A category action gets its category from the submenu afterwards.
            QString value;
            const bool prompt = info.value == SchedValue::Rate || info.value == SchedValue::Count;
            if (prompt && !promptScheduleValue(info.id, schedTr(info.name), value))
                return;

            auto* item = new QTreeWidgetItem(m_schedActionsTable);
            item->setText(0, schedTr(info.name));
            item->setText(1, value);
            item->setData(0, Qt::UserRole, info.id);
            m_schedActionsTable->setCurrentItem(item);
            scheduleActionsEdited();
        });
        if (target == addMenu)
            addMenu->insertAction(separator, act);
        else
            target->addAction(act);
    }

    auto* current = m_schedActionsTable->currentItem();
    const SchedActionInfo* currentInfo = current ? schedActionInfo(current->data(0, Qt::UserRole).toInt()) : nullptr;
    const bool currentCategory = currentInfo
        && (currentInfo->value == SchedValue::Category || currentInfo->value == SchedValue::UsenetCategory);
    if (currentCategory) {
        // -2 "All uncategorized" (only with categories), -1 "All", then each category
        // by its index; the value column holds that number, as in MFC. Usenet can't
        // pick out the uncategorized.
        auto* catMenu = menu.addMenu(tr("Select category"));
        const auto choose = [this, current](int index) {
            current->setText(1, QString::number(index));
            scheduleActionsEdited();
        };
        const int rows = m_feedDownloadCategoryCombo ? m_feedDownloadCategoryCombo->count() : 0;
        if (rows > 1 && currentInfo->value == SchedValue::Category)
            catMenu->addAction(tr("All uncategorized"), this, [choose] { choose(-2); });
        catMenu->addAction(tr("All"), this, [choose] { choose(-1); });
        for (int row = 1; row < rows; ++row) {
            const int index = m_feedDownloadCategoryCombo->itemData(row).toInt();
            catMenu->addAction(m_feedDownloadCategoryCombo->itemText(row), this,
                               [choose, index] { choose(index); });
        }
    } else if (current && currentInfo && currentInfo->value != SchedValue::None) {
        menu.addAction(tr("Edit Value"), this, [this, current]() {
            QString value = current->text(1);
            if (promptScheduleValue(current->data(0, Qt::UserRole).toInt(), current->text(0), value)) {
                current->setText(1, value);
                scheduleActionsEdited();
            }
        });
    }
    if (current) {
        menu.addAction(tr("Remove"), this, [this, current]() {
            delete current;
            scheduleActionsEdited();
        });
    }

    if (m_schedMenuHook)
        m_schedMenuHook(&menu);
    else
        menu.exec(m_schedActionsTable->viewport()->mapToGlobal(pos));
}

void OptionsDialog::loadSchedulerData()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    Ipc::IpcMessage req(Ipc::IpcMsgType::GetSchedules);
    // dialog may close before the reply lands
    m_ipc->sendRequest(std::move(req), [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid() || !resp.fieldBool(0))
            return;
        const QCborMap data = resp.fieldMap(1);

        const QScopedValueRollback quiet(m_loading, true);   // rows shown, not edited
        // entered before the core's list was there: kept, after it
        std::vector<SchedUiEntry> typed;
        if (!m_schedulesLoaded) {
            applyScheduleDetails();
            typed = m_schedEntries;
        }
        m_schedSelectedIndex = -1;
        m_schedEnabledCheck->setChecked(data.value(QStringLiteral("enabled")).toBool());

        m_schedEntries.clear();
        const QCborArray schedArr = data.value(QStringLiteral("schedules")).toArray();
        for (const auto& item : schedArr) {
            const QCborMap m = item.toMap();
            SchedUiEntry entry;
            entry.title = m.value(QStringLiteral("title")).toString();
            entry.startTime = static_cast<time_t>(m.value(QStringLiteral("startTime")).toInteger());
            entry.endTime = static_cast<time_t>(m.value(QStringLiteral("endTime")).toInteger());
            entry.day = static_cast<int>(m.value(QStringLiteral("day")).toInteger());
            entry.enabled = m.value(QStringLiteral("enabled")).toBool();

            const QCborArray actArr = m.value(QStringLiteral("actions")).toArray();
            for (const auto& actItem : actArr) {
                const QCborMap actMap = actItem.toMap();
                SchedUiEntry::Action act;
                act.type = static_cast<int>(actMap.value(QStringLiteral("action")).toInteger());
                act.value = actMap.value(QStringLiteral("value")).toString();
                entry.actions.push_back(act);
            }
            m_schedEntries.push_back(std::move(entry));
        }
        m_schedEntries.insert(m_schedEntries.end(), typed.begin(), typed.end());

        refreshScheduleTable();
        if (!m_schedEntries.empty())
            m_schedTable->setCurrentItem(m_schedTable->topLevelItem(0));
        m_schedulesLoaded = true;
        if (typed.empty())
            m_savedLists.schedules = coreLists().schedules;
        m_savedLists.scheduler = m_schedEnabledCheck->isChecked();
        m_savedSettings.insert(QStringLiteral("schedulerEnabled"), m_savedLists.scheduler);   // sent there too
    });
}

void OptionsDialog::saveSchedulerData()
{
    if (!m_ipc || !m_ipc->isConnected() || !m_schedulesLoaded)
        return;   // never read: an empty list here would wipe the core's

    Ipc::IpcMessage req(Ipc::IpcMsgType::SaveSchedules);
    req.append(m_schedEnabledCheck->isChecked());

    QCborArray schedArr;
    for (const auto& entry : m_schedEntries) {
        QCborMap m;
        m.insert(QStringLiteral("title"), entry.title);
        m.insert(QStringLiteral("startTime"), static_cast<qint64>(entry.startTime));
        m.insert(QStringLiteral("endTime"), static_cast<qint64>(entry.endTime));
        m.insert(QStringLiteral("day"), entry.day);
        m.insert(QStringLiteral("enabled"), entry.enabled);

        QCborArray actArr;
        for (const auto& act : entry.actions) {
            QCborMap actMap;
            actMap.insert(QStringLiteral("action"), act.type);
            actMap.insert(QStringLiteral("value"), act.value);
            actArr.append(actMap);
        }
        m.insert(QStringLiteral("actions"), actArr);
        schedArr.append(m);
    }
    req.append(schedArr);
    m_ipc->sendRequest(std::move(req));
}

// ---------------------------------------------------------------------------
// Placeholder page for unimplemented categories
// ---------------------------------------------------------------------------

QWidget* OptionsDialog::createPlaceholderPage(const QString& title)
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    auto* label = new QLabel(tr("The %1 settings page is not yet implemented.").arg(title), page);
    label->setAlignment(Qt::AlignCenter);
    label->setWordWrap(true);
    layout->addWidget(label);
    return page;
}

// ---------------------------------------------------------------------------
// Load settings into controls
// ---------------------------------------------------------------------------

namespace {

/// A SetPreferences message by key; the last one counts, as in the core
QHash<QString, QCborValue> settingsByKey(const Ipc::IpcMessage& msg)
{
    QHash<QString, QCborValue> map;
    for (int i = 0; i + 1 < msg.fieldCount(); i += 2)
        map.insert(msg.fieldString(i), msg.field(i + 1));
    return map;
}

} // namespace

void OptionsDialog::loadSettings()
{


    // GUI-only settings from local preferences
    m_promptOnExitCheck->setChecked(thePrefs.promptOnExit());
    m_startMinimizedCheck->setChecked(thePrefs.startMinimized());
    m_showSplashCheck->setChecked(thePrefs.showSplashScreen());
    m_enableOnlineSigCheck->setChecked(thePrefs.enableOnlineSignature());
#ifdef Q_OS_WIN
    m_enableMiniMuleCheck->setChecked(thePrefs.enableMiniMule());
#endif
    m_preventStandbyCheck->setChecked(thePrefs.preventStandby());
    m_startWithOSCheck->setChecked(thePrefs.startWithOS());
    m_versionCheckBox->setChecked(thePrefs.versionCheckEnabled());
    m_versionCheckDaysSpin->setValue(thePrefs.versionCheckDays());
    m_versionCheckDaysSpin->setEnabled(thePrefs.versionCheckEnabled());
    m_bringToFrontCheck->setChecked(thePrefs.bringToFrontOnLinkClick());
    {
        const QString lang = theUiState.language(thePrefs.language());
        int langIdx = m_langCombo->findData(lang);
        m_langCombo->setCurrentIndex(langIdx >= 0 ? langIdx : 0);
    }

    // Core settings
    const RemoteCore& savedCore = theUiState.remoteCore();
    const bool savedRemote = !savedCore.host.isEmpty();
    m_coreAddressEdit->setText(savedRemote ? savedCore.host : thePrefs.ipcListenAddress());
    m_corePortSpin->setValue(savedRemote ? savedCore.port : thePrefs.ipcPort());
    if (savedRemote)
        m_coreTokenEdit->setText(savedCore.token);
    else
        m_coreTokenEdit->setText(localToken());
    m_trustedCoresTree->clear();
    m_trustedCoresRemoved.clear();
    for (const auto& e : KnownCores::instance().entries()) {
        auto* item = new QTreeWidgetItem(m_trustedCoresTree);
        item->setText(0, e.hostPort);
        item->setText(1, e.fingerprint.left(23) + QStringLiteral("…"));
        item->setToolTip(1, e.fingerprint);
        item->setText(2, toDisplayString(e.firstSeen.toLocalTime()));
    }
    loadTunnelPeers();

    // Display page
    m_showTrayIconCheck->setChecked(thePrefs.showTrayIcon());
    m_minimizeToTrayCheck->setChecked(thePrefs.minimizeToTray());
    m_closeToTrayCheck->setChecked(thePrefs.closeToTray());
    m_minimizeToTrayCheck->setEnabled(thePrefs.showTrayIcon());
    m_closeToTrayCheck->setEnabled(thePrefs.showTrayIcon());
    refreshDateFormatSamples();
    m_dateFormatCombo->setCurrentIndex(static_cast<int>(dateFormatModeFromInt(theUiState.dateFormat())));
    m_downloadStatusFilterCheck->setChecked(theUiState.showDownloadStatusFilter());
    m_downloadSortHistoryCheck->setChecked(theUiState.downloadSortHistory());
    m_torrentStatusFilterCheck->setChecked(theUiState.showTorrentStatusFilter());
    m_hosterStatusFilterCheck->setChecked(theUiState.showHosterStatusFilter());
    for (const auto& [id, check] : std::as_const(m_searchMethodChecks))   // Extended page
        check->setChecked(!theUiState.hiddenSearchMethods().contains(id));
    m_showTaskbarProgressCheck->setChecked(theUiState.showTaskbarProgress());
    m_useOriginalIconsCheck->setChecked(thePrefs.useOriginalIcons());
    m_initialUseOriginalIcons = thePrefs.useOriginalIcons();
    m_showCountryFlagsCheck->setChecked(theUiState.showCountryFlags());
    m_systemFileIconsCheck->setChecked(theUiState.systemFileIcons());

    // Display - appearance
    m_colorSchemeCombo->setCurrentIndex(
        std::max(0, m_colorSchemeCombo->findData(theUiState.colorScheme())));
    m_initialColorScheme = theUiState.colorScheme();
    m_fontScaleCombo->setCurrentIndex(
        std::max(0, m_fontScaleCombo->findData(theUiState.fontScalePercent())));
    m_speedGraphBgCombo->setCurrentIndex(
        std::max(0, m_speedGraphBgCombo->findData(theUiState.speedGraphBackground())));

    // Display - font
    m_currentLogFont = thePrefs.logFont();
    if (!m_currentLogFont.isEmpty()) {
        QFont f;
        f.fromString(m_currentLogFont);
        m_fontPreviewLabel->setText(QStringLiteral("%1, %2pt").arg(f.family()).arg(f.pointSize()));
    }

    // Files page (GUI-only)
    m_watchClipboardCheck->setChecked(thePrefs.watchClipboard4ED2KLinks());
    m_videoPlayerCmdEdit->setText(thePrefs.videoPlayerCommand());
    m_videoPlayerArgsEdit->setText(thePrefs.videoPlayerArgs());

    // Notifications page (GUI-side)
    m_soundGroup->button(thePrefs.notifySoundType())->setChecked(true);
    m_soundFileEdit->setText(thePrefs.notifySoundFile());
    m_soundFileEdit->setEnabled(thePrefs.notifySoundType() == 1);
    m_soundBrowseBtn->setEnabled(thePrefs.notifySoundType() == 1);

    // IRC page (GUI-local)
    m_ircServerEdit->setText(thePrefs.ircServer());
    m_ircNickEdit->setText(thePrefs.ircNick());
    m_ircUseChannelFilterCheck->setChecked(thePrefs.ircUseChannelFilter());
    {
        const QString filter = thePrefs.ircChannelFilter();
        const auto parts = filter.split(QLatin1Char('|'));
        m_ircChannelFilterNameEdit->setText(parts.value(0));
        m_ircChannelFilterUsersSpin->setValue(parts.value(1).toInt());
    }
    m_ircChannelFilterNameEdit->setEnabled(thePrefs.ircUseChannelFilter());
    m_ircChannelFilterUsersSpin->setEnabled(thePrefs.ircUseChannelFilter());
    m_ircUsePerformCheck->setChecked(thePrefs.ircUsePerform());
    m_ircPerformEdit->setText(thePrefs.ircPerformString());
    m_ircPerformEdit->setEnabled(thePrefs.ircUsePerform());

    // Misc tree items: 0=help, 1=loadList, 2=timestamp, 3=ignoreParent->(0=misc,1=join,2=part,3=quit),
    // 4=allowAddFriend, 5=acceptLinks->(0=friendsOnly), 6=UTF-8
    for (const IrcTreeOption& opt : kIrcTreeOptions) {
        if (opt.get)
            ircTreeItem(opt.key)->setCheckState(0, (thePrefs.*opt.get)() ? Qt::Checked : Qt::Unchecked);
    }

    // Messages page (GUI-only)
    m_showSmileysCheck->setChecked(thePrefs.showSmileys());
    m_indicateRatingsCheck->setChecked(thePrefs.indicateRatings());
    m_chatSoundCheck->setChecked(thePrefs.chatSound());
    m_chatAlertCombo->setCurrentIndex(std::max(0, m_chatAlertCombo->findData(thePrefs.chatAlert())));
    m_chatUnreadBadgeCheck->setChecked(thePrefs.chatUnreadBadge());
    m_chatWebLinksCheck->setChecked(thePrefs.chatWebLinks());
    m_chatModStarCheck->setChecked(thePrefs.chatModStar());
    m_chatRoomMediaCheck->setChecked(thePrefs.chatRoomMedia());
    m_chatRoomVideosCheck->setChecked(thePrefs.chatRoomVideos());
    m_chatRoomVideosCheck->setEnabled(thePrefs.chatRoomMedia());

    // The GUI acts on this one (LogWidget, IpcClient), so its own copy is the truth;
    // GetPreferences never carried it, which loaded the box unticked every time.
    m_enableIpcLogCheck->setChecked(thePrefs.enableIpcLog());
    m_showUsenetLogCheck->setChecked(thePrefs.showUsenetLog());

    // Load daemon-owned settings: fetch synchronously from daemon if connected,
    // otherwise fall back to local thePrefs.
    m_loading = true;
    if (m_ipc && m_ipc->isConnected()) {
        // Shared rather than captured by reference: a reply landing after the timeout
        // used to write into this stack frame after it was gone.
        struct Pending {
            QCborMap prefs;
            QEventLoop* loop = nullptr;
        };
        const auto pending = std::make_shared<Pending>();
        QEventLoop loop;
        pending->loop = &loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        Ipc::IpcMessage req(Ipc::IpcMsgType::GetPreferences);
        const int seqId = m_ipc->sendRequest(std::move(req), [pending](const Ipc::IpcMessage& resp) {
            if (resp.fieldBool(0))
                pending->prefs = resp.fieldMap(1);
            if (pending->loop)
                pending->loop->quit();
        });
        if (seqId >= 0) {
            timeout.start(3000);
            loop.exec();
        }
        pending->loop = nullptr;
        m_ipc->cancelRequest(seqId);
        m_coreValuesShown = !pending->prefs.isEmpty();
        if (m_coreValuesShown)
            fillDaemonSettings(pending->prefs);
        else
            fillDaemonSettingsFromPrefs();
    } else {
        fillDaemonSettingsFromPrefs();
    }
    m_loading = false;
    m_savedSettings = settingsByKey(coreSettings());
    m_applyBtn->setEnabled(false);
    loadSchedulerData();
    loadNewsServers();
    loadIndexers();
    loadFeeds();
}

// ---------------------------------------------------------------------------
// Save settings from controls
// ---------------------------------------------------------------------------

bool OptionsDialog::saveSettings()
{
    // Detect proxy changes and warn the user
    int newProxyType = m_proxyEnableCheck->isChecked() ? m_proxyTypeCombo->currentIndex() : 0;
    const bool offline = m_ipc && !m_ipc->isConnected();   // nothing reaches the core: said after
    if (!offline && (newProxyType != thePrefs.proxyType()
        || m_proxyHostEdit->text() != thePrefs.proxyHost()
        || static_cast<uint16>(m_proxyPortSpin->value()) != thePrefs.proxyPort()
        || m_proxyAuthCheck->isChecked() != thePrefs.proxyEnablePassword()
        || m_proxyUserEdit->text() != thePrefs.proxyUser()
        || m_proxyPasswordEdit->text() != thePrefs.proxyPassword())) {
        QMessageBox::information(this, tr("Proxy"),
            tr("Proxy settings will only apply to new connections.\n"
               "Restart eMule for all connections to use the new proxy settings.\n\n"
               "News server connections switch over immediately."));
    }
    QString dohUrl = proxyDohUrlFromCombo();
    if (!dohUrl.isEmpty() && !isValidDohUrl(dohUrl)) {
        QMessageBox::warning(this, tr("Proxy"),
            tr("\"%1\" is no DNS over HTTPS URL (https://host/path). The default %2 is used instead.")
                .arg(dohUrl, defaultDohUrl()));
        dohUrl = defaultDohUrl();
    }
    const QStringList dohCustom = proxyDohCustomUrls();

    // GUI-only settings — save locally
    thePrefs.setPromptOnExit(m_promptOnExitCheck->isChecked());
    thePrefs.setStartMinimized(m_startMinimizedCheck->isChecked());
    thePrefs.setShowSplashScreen(m_showSplashCheck->isChecked());
    thePrefs.setEnableOnlineSignature(m_enableOnlineSigCheck->isChecked());
#ifdef Q_OS_WIN
    thePrefs.setEnableMiniMule(m_enableMiniMuleCheck->isChecked());
#endif
    thePrefs.setPreventStandby(m_preventStandbyCheck->isChecked());
    thePrefs.setVersionCheckEnabled(m_versionCheckBox->isChecked());
    thePrefs.setVersionCheckDays(m_versionCheckDaysSpin->value());
    thePrefs.setBringToFrontOnLinkClick(m_bringToFrontCheck->isChecked());

    // Language change requires restart. Kept in uistate.yml: the GUI cannot rely
    // on the core writing a preferences.yml it reads back (#75). The core still
    // gets it below, as the web UI's default.
    {
        const QString newLang = m_langCombo->currentData().toString();
        if (newLang != theUiState.language(thePrefs.language())) {
            theUiState.setLanguage(newLang);
            theUiState.save();   // a restart may follow at once
            thePrefs.setLanguage(newLang);
            QMessageBox::information(this, tr("Language"),
                tr("The language change will take effect after restarting the application."));
        }
    }

    // Start with OS: also when only the entry is off, e.g. starts another copy (#305)
    if (const bool startWithOS = m_startWithOSCheck->isChecked();
        startWithOS != thePrefs.startWithOS() || startWithOS != eMule::isAutoStartEnabled()) {
        thePrefs.setStartWithOS(startWithOS);
        eMule::setAutoStart(startWithOS);
    }

    // Trusted cores: removals only; the next connect pins afresh
    for (const QString& hostPort : std::as_const(m_trustedCoresRemoved))
        KnownCores::instance().remove(hostPort);
    m_trustedCoresRemoved.clear();

    // Paired phones: the core drops them and closes their tunnels at once
    if (m_ipc && m_ipc->isConnected()) {
        for (const QString& node : std::as_const(m_tunnelPeersRemoved)) {
            Ipc::IpcMessage msg(Ipc::IpcMsgType::RemoveTunnelPeer);
            msg.append(node);
            m_ipc->sendRequest(std::move(msg));
        }
        m_tunnelPeersRemoved.clear();
    }

    // Core settings — changes require restart
    {
        const RemoteCore saved = theUiState.remoteCore();
        const RemoteCore prefs{thePrefs.ipcListenAddress(), thePrefs.ipcPort(), localToken()};
        const RemoteCore shown = saved.host.isEmpty() ? prefs : saved;
        const RemoteCore wanted{m_coreAddressEdit->text().trimmed(),
                                static_cast<quint16>(m_corePortSpin->value()),
                                m_coreTokenEdit->text().trimmed()};
        if (wanted != shown) {
            const bool remote = CoreAttachment::isRemoteAddress(wanted.host);
            // Attached: this GUI keeps its local core, the next start uses that one again
            const bool attached = m_ipc && CoreAttachment::instance().stopsOnExit();
            if (remote && m_ipc && !attached) {
                // GUI-only file: the local core writes preferences.yml with its own address
                theUiState.setRemoteCore(wanted);
            } else if (!remote || !attached) {
                if (!remote) {
                    theUiState.setRemoteCore({});
                    CoreAttachment::forgetRemoteInPrefs(thePrefs.filePath(), wanted.host, wanted.port);
                }
                thePrefs.setIpcListenAddress(wanted.host);
                thePrefs.setIpcPort(wanted.port);
                if (wanted.token != shown.token)
                    thePrefs.setIpcTokens(wanted.token.isEmpty() ? QStringList{} : QStringList{wanted.token});
            }
            QMessageBox::information(this, tr("Core"), remote && attached
                ? tr("The core is attached to this GUI, so the next start uses the local core again.\n\n"
                     "To keep the remote address, detach the core first, then apply the address again.")
                : tr("Core connection settings will take effect after restarting the application."));
        }
    }

    // Display page
    thePrefs.setDepth3D(m_depth3DSlider->value());
    thePrefs.setTooltipDelay(m_tooltipDelaySpin->value());
    thePrefs.setShowTrayIcon(m_showTrayIconCheck->isChecked());
    thePrefs.setMinimizeToTray(m_minimizeToTrayCheck->isChecked());
    thePrefs.setCloseToTray(m_closeToTrayCheck->isChecked());
    thePrefs.setTransferDoubleClick(m_transferDoubleClickCheck->isChecked());
    thePrefs.setShowDwlPercentage(m_showDwlPercentageCheck->isChecked());
    thePrefs.setDownloadBarMode(m_downloadBarModeCombo->currentIndex());
    thePrefs.setSimpleUploadBar(m_simpleUploadBarCheck->isChecked());
    thePrefs.setShowNetworkNames(m_showNetworkNamesCheck->isChecked());
    // GUI-only like the language; applies now, lists repaint after the dialog
    theUiState.setDateFormat(m_dateFormatCombo->currentIndex());
    thePrefs.setDateFormat(m_dateFormatCombo->currentIndex());
    setDateFormat(dateFormatModeFromInt(m_dateFormatCombo->currentIndex()), m_langCombo->currentData().toString());
    thePrefs.setShowActiveDownloadsBold(m_showActiveDownloadsBoldCheck->isChecked());
    thePrefs.setShowRatesInTitle(m_showRatesInTitleCheck->isChecked());
    thePrefs.setShowStatusBarFreeSpace(m_showStatusBarFreeSpaceCheck->isChecked());
    thePrefs.setShowStatusBarSessionTotals(m_showStatusBarSessionTotalsCheck->isChecked());
    thePrefs.setShowCatTabInfos(m_showCatTabInfosCheck->isChecked());
    thePrefs.setCategoryTabLimit(m_categoryListCheck->isChecked() ? m_categoryTabLimitSpin->value() : 0);
    thePrefs.setCategoryListGroups(m_categoryListGroupsCheck->isChecked());
    thePrefs.setAutoRemoveFinishedDownloads(m_autoRemoveFinishedCheck->isChecked());
    thePrefs.setShowTransToolbar(m_showTransToolbarCheck->isChecked());
    if (m_downloadStatusFilterCheck->isChecked() != theUiState.showDownloadStatusFilter())
        theUiState.setShowDownloadStatusFilter(m_downloadStatusFilterCheck->isChecked());
    if (m_downloadSortHistoryCheck->isChecked() != theUiState.downloadSortHistory())
        theUiState.setDownloadSortHistory(m_downloadSortHistoryCheck->isChecked());
    if (m_torrentStatusFilterCheck->isChecked() != theUiState.showTorrentStatusFilter())
        theUiState.setShowTorrentStatusFilter(m_torrentStatusFilterCheck->isChecked());
    if (m_hosterStatusFilterCheck->isChecked() != theUiState.showHosterStatusFilter())
        theUiState.setShowHosterStatusFilter(m_hosterStatusFilterCheck->isChecked());
    {
        QList<int> hidden;   // Extended page, GUI-only
        for (const auto& [id, check] : std::as_const(m_searchMethodChecks))
            if (!check->isChecked())
                hidden.append(id);
        theUiState.setHiddenSearchMethods(hidden);
    }
    thePrefs.setShowSpeedGraph(m_showSpeedGraphCheck->isChecked());
    thePrefs.setSpeedGraphTimeRangeMin(static_cast<uint32_t>(m_speedGraphTimeSpin->value()));
    thePrefs.setStoreSearches(m_storeSearchesCheck->isChecked());
    if (m_showTaskbarProgressCheck->isChecked() != theUiState.showTaskbarProgress())
        theUiState.setShowTaskbarProgress(m_showTaskbarProgressCheck->isChecked());
    thePrefs.setDisableKnownClientList(m_disableKnownClientListCheck->isChecked());
    thePrefs.setDisableQueueList(m_disableQueueListCheck->isChecked());
    thePrefs.setUseAutoCompletion(m_useAutoCompletionCheck->isChecked());
    thePrefs.setUseOriginalIcons(m_useOriginalIconsCheck->isChecked());
    thePrefs.setShowExtControls(m_showExtControlsCheck->isChecked());
    // Keep the GUI's copy of this view-flag current so the server panel's manual-order
    // display mode and Move Up/Down menu reflect the change immediately (#24).
    thePrefs.setUseUserSortedServerList(m_useUserSortedServerListCheck->isChecked());
    thePrefs.setEnableIpcLog(m_enableIpcLogCheck->isChecked());
    thePrefs.setShowUsenetLog(m_showUsenetLogCheck->isChecked());
    thePrefs.setStartCoreWithConsole(m_startCoreWithConsoleCheck->isChecked());
    if (m_showCountryFlagsCheck->isChecked() != theUiState.showCountryFlags()) {
        theUiState.setShowCountryFlags(m_showCountryFlagsCheck->isChecked());
        CountryFlags::setSettings(m_showCountryFlagsCheck->isChecked());
    }
    if (m_systemFileIconsCheck->isChecked() != theUiState.systemFileIcons()) {
        theUiState.setSystemFileIcons(m_systemFileIconsCheck->isChecked());
        setSystemFileIcons(m_systemFileIconsCheck->isChecked());
        for (QWidget* widget : QApplication::allWidgets())
            widget->update();   // the lists ask for their icons when painted
    }
    if (m_useOriginalIconsCheck->isChecked() != m_initialUseOriginalIcons) {
        QMessageBox::information(this, tr("Icons"),
            tr("The icon change will take effect after restarting the application."));
        m_initialUseOriginalIcons = m_useOriginalIconsCheck->isChecked();
    }

    // Display - appearance
    // only a combo change: a skin may have set the theme while Options was open
    if (const int scheme = m_colorSchemeCombo->currentData().toInt();
        scheme != m_initialColorScheme && scheme != theUiState.colorScheme()) {
        m_initialColorScheme = scheme;
        theUiState.setColorScheme(scheme);
        if (applyColorScheme(scheme, false)) {
            refreshThemedWidgets();
        } else {
            QMessageBox::information(this, tr("Theme"),
                tr("The theme change will take effect after restarting the application."));
        }
    }
    if (const int mode = m_speedGraphBgCombo->currentData().toInt();
        mode != theUiState.speedGraphBackground()) {
        theUiState.setSpeedGraphBackground(mode);
        refreshThemedWidgets(); // repaints the toolbar graph
    }
    if (const int percent = m_fontScaleCombo->currentData().toInt();
        percent != theUiState.fontScalePercent()) {
        theUiState.setFontScalePercent(percent);
        QMessageBox::information(this, tr("Font size"),
            tr("The font size change will take effect after restarting the application."));
    }

    // Display - font
    thePrefs.setLogFont(m_currentLogFont);

    // Connection page (GUI-only display setting)
    thePrefs.setShowOverhead(m_overheadCheck->isChecked());

    // Files page (GUI-only)
    thePrefs.setWatchClipboard4ED2KLinks(m_watchClipboardCheck->isChecked());
    thePrefs.setUseAdvancedCalcRemainingTime(m_advancedCalcRemainingCheck->isChecked());
    thePrefs.setVideoPlayerCommand(m_videoPlayerCmdEdit->text());
    thePrefs.setVideoPlayerArgs(m_videoPlayerArgsEdit->text());
    thePrefs.setAutoCleanupFilenames(m_autoCleanupFilenamesCheck->isChecked());
    thePrefs.setFilenameCleanups(m_filenameCleanups);

    // Notifications page (GUI-side)
    thePrefs.setNotifySoundType(m_soundGroup->checkedId());
    thePrefs.setNotifySoundFile(m_soundFileEdit->text());

    // IRC page (GUI-local)
    thePrefs.setIrcServer(m_ircServerEdit->text());
    thePrefs.setIrcNick(m_ircNickEdit->text());
    thePrefs.setIrcUseChannelFilter(m_ircUseChannelFilterCheck->isChecked());
    thePrefs.setIrcChannelFilter(
        m_ircChannelFilterNameEdit->text() + QLatin1Char('|')
        + QString::number(m_ircChannelFilterUsersSpin->value()));
    thePrefs.setIrcUsePerform(m_ircUsePerformCheck->isChecked());
    thePrefs.setIrcPerformString(m_ircPerformEdit->text());

    for (const IrcTreeOption& opt : kIrcTreeOptions) {
        if (opt.set)
            (thePrefs.*opt.set)(ircTreeItem(opt.key)->checkState(0) == Qt::Checked);
    }

    // Messages page (GUI-only)
    thePrefs.setShowSmileys(m_showSmileysCheck->isChecked());
    thePrefs.setIndicateRatings(m_indicateRatingsCheck->isChecked());
    thePrefs.setChatSound(m_chatSoundCheck->isChecked());
    thePrefs.setChatAlert(m_chatAlertCombo->currentData().toInt());
    thePrefs.setChatUnreadBadge(m_chatUnreadBadgeCheck->isChecked());
    thePrefs.setChatWebLinks(m_chatWebLinksCheck->isChecked());
    thePrefs.setChatModStar(m_chatModStarCheck->isChecked());
    thePrefs.setChatRoomPrivateMessages(m_chatRoomPrivateCheck->isChecked());
    thePrefs.setChatRoomMedia(m_chatRoomMediaCheck->isChecked());
    thePrefs.setChatRoomVideos(m_chatRoomVideosCheck->isChecked());

    // Statistics page — always save locally for immediate GUI effect
    thePrefs.setGraphsUpdateSec(static_cast<uint32>(m_statsGraphUpdateSlider->value()));
    thePrefs.setStatsAverageMinutes(static_cast<uint32>(m_statsAvgTimeSlider->value()));
    thePrefs.setStatsUpdateSec(static_cast<uint32>(m_statsTreeUpdateSlider->value()));
    thePrefs.setFillGraphs(m_statsFillGraphsCheck->isChecked());
    thePrefs.setStatsConnectionsMax(static_cast<uint32>(m_statsYScaleSpin->value()));
    {
        static constexpr int ratioValues[] = {1, 2, 3, 4, 5, 10, 20};
        int ri = m_statsRatioCombo->currentIndex();
        thePrefs.setStatsConnectionsRatio(static_cast<uint32>(ri >= 0 && ri < 7 ? ratioValues[ri] : 3));
    }

    // Core settings: the core is the only writer of preferences.yml
    bool saved = true;
    if (m_ipc) {
        CoreAttachment::saveGuiOwnPrefs();   // that file is not this one with a remote or Docker core
        saved = sendCoreSettings();
    } else {
        // No core at all: save locally
        m_ed3kPages->saveLocal();
        thePrefs.setNick(m_nickEdit->text());
        thePrefs.setMaxGraphDownloadRate(static_cast<uint32>(m_capacityDownloadSpin->value()));
        thePrefs.setMaxGraphUploadRate(static_cast<uint32>(m_capacityUploadSpin->value()));
        thePrefs.setMaxDownload(m_downloadLimitCheck->isChecked() ? static_cast<uint32>(m_downloadLimitSlider->value()) : 0);
        thePrefs.setMaxUpload(m_uploadLimitCheck->isChecked() ? static_cast<uint32>(m_uploadLimitSlider->value()) : 0);
        thePrefs.setGlobalLimitUsenet(m_limitUsenetCheck->isChecked());
        thePrefs.setGlobalLimitBt(m_limitBtCheck->isChecked());
        thePrefs.setGlobalLimitHoster(m_limitHosterCheck->isChecked());
        thePrefs.setPort(static_cast<uint16>(m_tcpPortSpin->value()));
        thePrefs.setUdpPort(static_cast<uint16>(udpPortValue()));
        if (m_ed3kPages->portJoined())
            thePrefs.setEd3kUdpPort(static_cast<uint16>(m_tcpPortSpin->value()));
        thePrefs.setRandomizePortsAtStart(m_randomPortsCheck->isChecked());
        thePrefs.setRandomPortMin(static_cast<uint16>(m_randomPortMinSpin->value()));
        thePrefs.setRandomPortMax(static_cast<uint16>(m_randomPortMaxSpin->value()));
        thePrefs.setEnableUPnP(m_upnpCheck->isChecked());
        thePrefs.setMaxSourcesPerFile(static_cast<uint16>(m_maxSourcesSpin->value()));
        thePrefs.setMaxConnections(static_cast<uint16>(m_maxConnectionsSpin->value()));
        thePrefs.setAutoConnect(m_autoConnectCheck->isChecked());
        thePrefs.setReconnect(m_reconnectCheck->isChecked());
        thePrefs.setConnectionChecker(m_connCheckerCheck->isChecked());
        thePrefs.setConnectionCheckerUrl(m_connCheckerUrlEdit->text());
        thePrefs.setShowOverhead(m_overheadCheck->isChecked());
        thePrefs.setKadEnabled(m_kadEnabledCheck->isChecked());
        thePrefs.setNetworkED2K(m_ed2kEnabledCheck->isChecked());
        thePrefs.setIpv6UsePrivacyAddress(m_ipv6PrivacyAddressCheck->isChecked());

        // Server page fallback
        thePrefs.setSafeServerConnect(m_safeServerConnectCheck->isChecked());
        thePrefs.setNatTraversal(m_natTraversalCheck->isChecked());
        thePrefs.setNatDialUnlistedServers(m_natDialUnlistedCheck->isChecked());
        thePrefs.setAutoConnectStaticOnly(m_autoConnectStaticOnlyCheck->isChecked());
        thePrefs.setUseServerPriorities(m_useServerPrioritiesCheck->isChecked());
        thePrefs.setAddServersFromServer(m_addServersFromServerCheck->isChecked());
        thePrefs.setUseUserSortedServerList(m_useUserSortedServerListCheck->isChecked());
        thePrefs.setAddServersFromClients(m_addServersFromClientsCheck->isChecked());
        thePrefs.setDeadServerRetries(static_cast<uint32>(m_deadServerRetriesSpin->value()));
        thePrefs.setRemoveDeadServers(m_removeDeadServersCheck->isChecked());
        thePrefs.setGlobalSearchMaxFiles(static_cast<uint32>(m_globalSearchMaxFilesSpin->value()));
        thePrefs.setAutoUpdateServerList(m_autoUpdateServerListCheck->isChecked());
        thePrefs.setServerListURLs(m_serverListURLs);
        thePrefs.setSmartLowIdCheck(m_smartLowIdCheck->isChecked());
        thePrefs.setServerPreferIPv6(m_serverPreferIPv6Check->isChecked());
        thePrefs.setReachabilityWatch(m_reachabilityWatchCheck->isChecked());
        thePrefs.setManualServerHighPriority(m_manualHighPrioCheck->isChecked());

        // Proxy page fallback
        thePrefs.setProxyType(m_proxyEnableCheck->isChecked() ? m_proxyTypeCombo->currentIndex() : 0);
        thePrefs.setProxyHost(m_proxyHostEdit->text());
        thePrefs.setProxyPort(static_cast<uint16>(m_proxyPortSpin->value()));
        thePrefs.setProxyEnablePassword(m_proxyAuthCheck->isChecked());
        thePrefs.setProxyUser(m_proxyUserEdit->text());
        thePrefs.setProxyPassword(m_proxyPasswordEdit->text());
        thePrefs.setUsenetUseProxy(m_proxyUsenetCheck->isChecked());
        thePrefs.setProxyDohUrls(dohCustom);
        thePrefs.setProxyDohUrl(dohUrl);

        // Directories page fallback
        thePrefs.setIncomingDir(m_incomingDirEdit->text());
        thePrefs.setTempDirs(tempDirsFromEdit());
        thePrefs.editSharedDirs(m_folderTreeModel->sharedDirsEdit());
        m_folderTreeModel->sharedDirsSent();

        // Files page (daemon-side) fallback
        thePrefs.setAddNewFilesPaused(m_addFilesPausedCheck->isChecked());
        thePrefs.setUseSaveLoadSources(m_saveLoadSourcesCheck->isChecked());
        thePrefs.setAutoDownloadPriority(m_autoDownloadPrioCheck->isChecked());
        thePrefs.setAutoSharedFilesPriority(m_autoSharedFilesPrioCheck->isChecked());
        thePrefs.setTransferFullChunks(m_transferFullChunksCheck->isChecked());
        thePrefs.setPreviewPrio(m_previewPrioCheck->isChecked());
        thePrefs.setDownloadSeeking(m_downloadSeekingCheck->isChecked());
        thePrefs.setPreviewSkipsGaps(m_previewSkipsGapsCheck->isChecked());
        thePrefs.setStartNextPausedFile(m_startNextPausedCheck->isChecked());
        thePrefs.setStartNextPausedFileSameCat(m_preferSameCatCheck->isChecked());
        thePrefs.setStartNextPausedFileOnlySameCat(m_onlySameCatCheck->isChecked());
        thePrefs.setRememberDownloadedFiles(m_rememberDownloadedCheck->isChecked());
        thePrefs.setRememberCancelledFiles(m_rememberCancelledCheck->isChecked());
        thePrefs.setAutoRenameToMajorityName(m_autoRenameMajorityCheck->isChecked());
        thePrefs.setWatchSharedDirs(m_watchSharedDirsCheck->isChecked());
        thePrefs.setSharedDirsPollMinutes(m_sharedDirsPollSpin->value());
        thePrefs.setSeenFileIndex(m_seenFileIndexCheck->isChecked());
        thePrefs.setArchivePasswords(archivePasswordLines());
        thePrefs.setSkippedShareExtensions(skippedShareExtensionList());
        thePrefs.setArchiveRecursiveExtract(m_archiveRecursiveCheck->isChecked());

        // Notifications page (daemon-side) fallback
        thePrefs.setNotifyOnLog(m_notifyLogCheck->isChecked());
        thePrefs.setNotifyOnChat(m_notifyChatCheck->isChecked());
        thePrefs.setNotifyOnChatMsg(m_notifyChatMsgCheck->isChecked());
        thePrefs.setNotifyOnDownloadAdded(m_notifyDownloadAddedCheck->isChecked());
        thePrefs.setNotifyOnDownloadFinished(m_notifyDownloadFinishedCheck->isChecked());
        thePrefs.setNotifyOpenFinishedOnClick(m_notifyOpenFinishedCheck->isChecked());
        thePrefs.setNotifyOnNewVersion(m_notifyNewVersionCheck->isChecked());
        thePrefs.setNotifyOnUrgent(m_notifyUrgentCheck->isChecked());
        thePrefs.setNotifyEmailEnabled(m_emailEnabledCheck->isChecked());
        thePrefs.setNotifyEmailSmtpServer(m_smtpServer);
        thePrefs.setNotifyEmailSmtpPort(static_cast<uint16>(m_smtpPort));
        thePrefs.setNotifyEmailSmtpAuth(m_smtpAuth);
        thePrefs.setNotifyEmailSmtpSecurity(m_smtpSecurity);
        thePrefs.setNotifyEmailSmtpUser(m_smtpUser);
        thePrefs.setNotifyEmailSmtpPassword(m_smtpPassword);
        thePrefs.setNotifyEmailRecipient(m_emailRecipientEdit->text());
        thePrefs.setNotifyEmailSender(m_emailSenderEdit->text());

        // Messages and Comments page (daemon-side) fallback
        thePrefs.setMsgOnlyFriends(m_msgFriendsOnlyCheck->isChecked());
        thePrefs.setEnableSpamFilter(m_advancedSpamFilterCheck->isChecked());
        thePrefs.setUseChatCaptchas(m_requireCaptchaCheck->isChecked());
        thePrefs.setMessageFilter(m_messageFilterEdit->text());
        thePrefs.setCommentFilter(m_commentFilterEdit->text());

        // Security page (daemon-side) fallback
        thePrefs.setIpFilterEnabled(m_ipFilterEnabledCheck->isChecked());
        thePrefs.setFilterServerByIP(m_filterServersByIPCheck->isChecked());
        thePrefs.setIpFilterLevel(static_cast<uint32>(m_ipFilterLevelSpin->value()));
        thePrefs.setViewSharedFilesAccess(m_viewSharedGroup->checkedId());
        thePrefs.setEd3kBrowseAccess(m_ed3kBrowseGroup->checkedId());
        thePrefs.setEd3kBrowseAnon(m_ed3kBrowseAnonCheck->isChecked());
        thePrefs.setCryptLayerSupported(!m_cryptLayerDisableCheck->isChecked());
        thePrefs.setCryptLayerRequested(m_cryptLayerRequestedCheck->isChecked());
        thePrefs.setCryptLayerRequired(m_cryptLayerRequiredCheck->isChecked());
        thePrefs.setNatTraversalStrictObfuscation(m_natTraversalStrictObfuscationCheck->isChecked());
        thePrefs.setUseSecureIdent(m_useSecureIdentCheck->isChecked());
        thePrefs.setEnableSearchResultFilter(m_enableSearchResultFilterCheck->isChecked());
        thePrefs.setAntiLeecher(m_antiLeecherCheck->isChecked());
        thePrefs.setAntiLeecherLevel(m_antiLeecherLevelCombo->currentIndex());
        thePrefs.setClientAnalyzer(m_clientAnalyzerCheck->isChecked());
        thePrefs.setIpFilterUpdateUrl(urlPrefFieldValue(m_ipFilterUpdateUrlEdit,
                                                        Preferences::kDefaultIpFilterUpdateUrl));
        thePrefs.setIpFilterAutoUpdate(m_ipFilterAutoUpdateCheck->isChecked());
        thePrefs.setIpFilterUpdateDays(m_ipFilterUpdateDaysSpin->value());
        thePrefs.setGeoIpSource(geoIpSourceSelection());
        thePrefs.setGeoIpAccountId(m_geoIpAccountEdit->text().trimmed());
        thePrefs.setGeoIpLicenseKey(m_geoIpLicenseEdit->text().trimmed());
        thePrefs.setGeoIpAutoUpdate(m_geoIpAutoUpdateCheck->isChecked());

        // Statistics page fallback
        thePrefs.setGraphsUpdateSec(static_cast<uint32>(m_statsGraphUpdateSlider->value()));
        thePrefs.setStatsAverageMinutes(static_cast<uint32>(m_statsAvgTimeSlider->value()));
        thePrefs.setStatsUpdateSec(static_cast<uint32>(m_statsTreeUpdateSlider->value()));
        thePrefs.setFillGraphs(m_statsFillGraphsCheck->isChecked());
        thePrefs.setStatsConnectionsMax(static_cast<uint32>(m_statsYScaleSpin->value()));
        {
            static constexpr int ratioValues[] = {1, 2, 3, 4, 5, 10, 20};
            int ri = m_statsRatioCombo->currentIndex();
            thePrefs.setStatsConnectionsRatio(static_cast<uint32>(ri >= 0 && ri < 7 ? ratioValues[ri] : 3));
        }

        // Extended page fallback
        thePrefs.setMaxConsPerFive(static_cast<uint16>(m_maxConPerFiveSpin->value()));
        thePrefs.setMaxHalfConnections(static_cast<uint16>(m_maxHalfOpenSpin->value()));
        thePrefs.setMaxServedBuddies(static_cast<uint16>(m_maxServedBuddiesSpin->value()));
        thePrefs.setServerKeepAliveTimeout(static_cast<uint32>(m_serverKeepAliveSpin->value()) * 60000);
        thePrefs.setFilterLANIPs(m_filterLANIPsCheck->isChecked());
        thePrefs.setCheckDiskspace(m_checkDiskspaceCheck->isChecked());
        thePrefs.setMinFreeDiskSpace(static_cast<uint64>(m_minFreeDiskSpaceSpin->value()) * 1024 * 1024);
        thePrefs.setLogToDiskCore(m_logToDiskCoreCheck->isChecked());
        thePrefs.setLogToDiskGui(m_logToDiskGuiCheck->isChecked());
        thePrefs.setVerbose(m_verboseCheck->isChecked());
        thePrefs.setCloseUPnPOnExit(m_closeUPnPCheck->isChecked());
        thePrefs.setPortMapProtocols(portMapProtocolMask());
        thePrefs.setPortMapIPv6(m_portMapIPv6Check->isChecked());
        thePrefs.setPortMapLeaseSecs(static_cast<uint32>(m_portMapLeaseSpin->value()));
        thePrefs.setFileBufferSize(static_cast<uint32>(m_fileBufferSlider->value()) * 16384);
        thePrefs.setUseCreditSystem(m_useCreditSystemCheck->isChecked());
        thePrefs.setRememberUploadQueue(m_rememberUploadQueueCheck->isChecked());
        thePrefs.setA4afSaveCpu(m_a4afSaveCpuCheck->isChecked());
        thePrefs.setDisableEd2k(m_disableEd2kCheck->isChecked());
        thePrefs.setAutoArchivePreviewStart(!m_disableArchPreviewCheck->isChecked());
        thePrefs.setEd2kHostname(m_ed2kHostnameEdit->text());
        thePrefs.setEd2kLinkAdvertiseIPv6(m_ed2kLinkAdvertiseIPv6Check->isChecked());
        thePrefs.setCommitFiles(m_commitFilesGroup->checkedId());
        thePrefs.setHashingDiskLoad(m_hashingDiskLoadSpin->value());
        thePrefs.setExtractMetaData(m_extractMetaDataGroup->checkedId());
        thePrefs.setLogSourceExchange(m_logSourceExchangeCheck->isChecked());
        thePrefs.setServerVerboseLog(m_serverVerboseCheck->isChecked());
        thePrefs.setBtVerboseLog(m_btVerboseCheck->isChecked());
        thePrefs.setBtPeerConnectLog(m_btPeerConnectCheck->isChecked());
        thePrefs.setHosterVerboseLog(m_hosterVerboseCheck->isChecked());
        thePrefs.setEd3kVerboseLog(m_ed3kVerboseCheck->isChecked());
        thePrefs.setUsenetVerboseLog(m_usenetVerboseCheck->isChecked());
        thePrefs.setSharedFilesVerboseLog(m_sharedFilesVerboseCheck->isChecked());
        thePrefs.setUssVerboseLog(m_ussVerboseCheck->isChecked());
        thePrefs.setLogBannedClients(m_logBannedClientsCheck->isChecked());
        thePrefs.setLogRatingDescReceived(m_logRatingDescCheck->isChecked());
        thePrefs.setLogSecureIdent(m_logSecureIdentCheck->isChecked());
        thePrefs.setLogFilteredIPs(m_logFilteredIPsCheck->isChecked());
        thePrefs.setLogFileSaving(m_logFileSavingCheck->isChecked());
        thePrefs.setLogA4AF(m_logA4AFCheck->isChecked());
        thePrefs.setLogUlDlEvents(m_logUlDlEventsCheck->isChecked());
        thePrefs.setLogRawSocketPackets(m_logRawSocketPacketsCheck->isChecked());
        thePrefs.setLogMemoryUsage(m_logMemoryUsageCheck->isChecked());
        thePrefs.setLogWebServer(m_logWebServerCheck->isChecked());
        thePrefs.setLogPublicIP(m_logPublicIPCheck->isChecked());
        thePrefs.setLogFakeCheckShared(m_logFakeCheckSharedCheck->isChecked());
        // USS
        thePrefs.setDynUpEnabled(m_dynUpEnabledCheck->isChecked());
        thePrefs.setMinUpload(static_cast<uint32>(m_dynUpMinUploadSpin->value()));
        thePrefs.setDynUpPingTolerance(m_dynUpPingToleranceSpin->value());
        thePrefs.setDynUpPingToleranceMs(m_dynUpPingToleranceMsSpin->value());
        thePrefs.setDynUpUseMillisecondPingTolerance(m_dynUpRadioMs->isChecked());
        thePrefs.setDynUpGoingUpDivider(m_dynUpGoingUpSpin->value());
        thePrefs.setDynUpGoingDownDivider(m_dynUpGoingDownSpin->value());
        thePrefs.setDynUpNumberOfPings(m_dynUpNumPingsSpin->value());
        thePrefs.setQueueSize(static_cast<uint32>(m_queueSizeSlider->value()) * 100);
        thePrefs.setUploadSlotTargetRate(slotRateValue());
        thePrefs.setUploadUnderfillSlots(m_underfillSlotsCheck->isChecked());

        thePrefs.setAllocFullFile(m_allocFullFileCheck->isChecked());
#ifdef Q_OS_WIN
        thePrefs.setSparsePartFiles(m_sparsePartFilesCheck->isChecked());
        thePrefs.setResolveShellLinks(m_resolveShellLinksCheck->isChecked());
        thePrefs.setMultiUserSharing(m_multiUserSharingGroup->checkedId());
#endif

        thePrefs.save();
    }

    applyScheduleDetails();   // the open schedule counts without its own Apply (#3)
    saveSchedulerData();
    saveNewsServers();
    // GUI-only, so it never travels over SetPreferences: the daemon owns
    // preferences.yml and knows nothing about the desktop it is not running on,
    // and it is this executable's path that gets registered.
    if (QCheckBox* cnl = m_ed3kPages->clickNLoadCheck(); cnl && cnl->isChecked() != theUiState.clickNLoad())
        theUiState.setClickNLoad(cnl->isChecked());
    if (QCheckBox* renew = m_ed3kPages->hosterRenewCheck(); renew && renew->isChecked() != theUiState.hosterRenewAsk())
        theUiState.setHosterRenewAsk(renew->isChecked());
#ifdef Q_OS_MACOS
    // macOS: the system keeps the choice, so only a change from what was shown is applied
    {
        const gui::FileAssociation::FileTypes wanted{
            .nzb = m_associateNzbCheck ? m_associateNzbCheck->isChecked() : m_claimedTypes.nzb,
            .torrent = m_associateTorrentCheck ? m_associateTorrentCheck->isChecked() : m_claimedTypes.torrent,
            .ed2k = m_associateEd2kCheck ? m_associateEd2kCheck->isChecked() : m_claimedTypes.ed2k,
            .dlc = m_ed3kPages->associateDlcCheck() ? m_ed3kPages->associateDlcCheck()->isChecked() : m_claimedTypes.dlc};
        // the live default, not the one loaded: another app may have taken a type since
        if (wanted != gui::FileAssociation::claimedTypes()) {
            QString assocError;
            if (!gui::FileAssociation::applyFileTypes(wanted, assocError)) {
                QMessageBox::warning(this, tr("File types"),
                                     tr("Could not update the file associations: %1").arg(assocError));
            }
            m_claimedTypes = gui::FileAssociation::claimedTypes();
        }
    }
#else
    // before the claim below: portable mode first notes what it replaces
    if (m_portableCheck->isChecked() != theUiState.portableMode())
        theUiState.setPortableMode(m_portableCheck->isChecked());
    // against what the boxes showed: a type another program took shows off, and ticking
    // it takes it back; an untouched box changes nothing
    QCheckBox* const dlcCheck = m_ed3kPages->associateDlcCheck();
    const bool nzbChanged = m_associateNzbCheck && m_associateNzbCheck->isChecked() != m_claimedTypes.nzb;
    const bool torrentChanged = m_associateTorrentCheck && m_associateTorrentCheck->isChecked() != m_claimedTypes.torrent;
    const bool dlcChanged = dlcCheck && dlcCheck->isChecked() != m_claimedTypes.dlc;
    if (nzbChanged)
        theUiState.setAssociateNzbFiles(m_associateNzbCheck->isChecked());
    if (torrentChanged)
        theUiState.setAssociateTorrentFiles(m_associateTorrentCheck->isChecked());
    if (dlcChanged)
        theUiState.setAssociateDlcFiles(dlcCheck->isChecked());
    const bool reclaim = (nzbChanged && m_associateNzbCheck->isChecked())
                         || (torrentChanged && m_associateTorrentCheck->isChecked())
                         || (dlcChanged && dlcCheck->isChecked());
    if (theUiState.firstStartWizardDone()) {
        // only what changed, of the enabled networks (#121); again once the core's prefs are mirrored
        applyDesktopIntegration();
        // ticked again: the default too, even when the stored switch was on all along
        if (reclaim)
            applyFileTypesNow(/*setDefault*/ true);
    }
    if (nzbChanged || torrentChanged || dlcChanged)
        m_claimedTypes = shownFileTypes();
#endif
    theUiState.setAddLinksWithoutConfirm(m_addLinksDirectCheck->isChecked());
    theUiState.setKnownLinkPopup(m_knownLinkPopupCheck->isChecked());

    saveIndexers();
    saveFeeds();

    // The graph palette is GUI-only state, so it goes to uistate.yml rather than over
    // SetPreferences. The tray meter picks its colour up on the next 1 s rate tick.
    theUiState.setStatsColors(m_statsColors);

    // Apply settings to live statistics panel
    if (m_statsPanel)
        m_statsPanel->applySettings();
    return saved;
}

// ---------------------------------------------------------------------------
// Private: fill daemon-owned widgets from IPC response (QCborMap)
// ---------------------------------------------------------------------------

void OptionsDialog::fillDaemonSettings(const QCborMap& prefs)
{
    fillDisplaySettings(prefs);
    m_nickEdit->setText(prefs.value(QStringLiteral("nick")).toString());

    // Connection page
    auto capDown = static_cast<int>(prefs.value(QStringLiteral("maxGraphDownloadRate")).toInteger(100));
    auto capUp   = static_cast<int>(prefs.value(QStringLiteral("maxGraphUploadRate")).toInteger(100));
    m_capacityDownloadSpin->setValue(capDown);
    m_capacityUploadSpin->setValue(capUp);

    auto maxDown = static_cast<int>(prefs.value(QStringLiteral("maxDownload")).toInteger(0));
    auto maxUp   = static_cast<int>(prefs.value(QStringLiteral("maxUpload")).toInteger(0));
    // An unlimited (0) limit parks its slider at the capacity, so ticking the box later
    // offers the line rate rather than the slider's floor of 1 KB/s
    // (MFC PPgConnection.cpp:177-184).
    m_downloadLimitCheck->setChecked(maxDown > 0);
    m_downloadLimitSlider->setEnabled(maxDown > 0);
    m_downloadLimitLabel->setEnabled(maxDown > 0);
    m_downloadLimitSlider->setValue(maxDown > 0 ? maxDown : capDown);
    m_uploadLimitCheck->setChecked(maxUp > 0);
    m_uploadLimitSlider->setEnabled(maxUp > 0);
    m_uploadLimitLabel->setEnabled(maxUp > 0);
    m_uploadLimitSlider->setValue(maxUp > 0 ? maxUp : capUp);
    m_limitUsenetCheck->setChecked(prefs.value(QStringLiteral("globalLimitUsenet")).toBool(true));
    m_limitBtCheck->setChecked(prefs.value(QStringLiteral("globalLimitBt")).toBool(true));
    m_limitHosterCheck->setChecked(prefs.value(QStringLiteral("globalLimitHoster")).toBool(true));
    // valueChanged stays quiet when the value didn't move, so set the labels here too.
    m_downloadLimitLabel->setText(limitText(m_downloadLimitSlider->value()));
    m_uploadLimitLabel->setText(limitText(m_uploadLimitSlider->value()));

    showComboSelection(m_bindInterfaceCombo, prefs.value(QStringLiteral("bindAddress")).toString());
    requestNetworkInterfaces();
    requestPortMapStatus();

    auto tcpPort = static_cast<int>(prefs.value(QStringLiteral("port")).toInteger(5662));
    auto udpPort = static_cast<int>(prefs.value(QStringLiteral("udpPort")).toInteger(5672));
    m_tcpPortSpin->setValue(tcpPort);
    if (udpPort != 0)
        m_udpPortSpin->setValue(udpPort);
    else if (m_udpPortSpin->value() <= 1)
        m_udpPortSpin->setValue(5672);
    setUdpOff(udpPort == 0);
    setPortsJoined(udpPort != 0 && udpPort == tcpPort);
    m_randomPortsCheck->setChecked(prefs.value(QStringLiteral("randomizePortsAtStart")).toBool(false));
    m_randomPortMinSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("randomPortMin")).toInteger(50000)));
    m_randomPortMaxSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("randomPortMax")).toInteger(60000)));
    m_randomPortMinSpin->setEnabled(m_randomPortsCheck->isChecked());
    m_randomPortMaxSpin->setEnabled(m_randomPortsCheck->isChecked());

    m_upnpCheck->setChecked(prefs.value(QStringLiteral("enableUPnP")).toBool());
    m_maxSourcesSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("maxSourcesPerFile")).toInteger(400)));
    m_maxConnectionsSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("maxConnections")).toInteger(500)));
    m_autoConnectCheck->setChecked(prefs.value(QStringLiteral("autoConnect")).toBool());
    m_reconnectCheck->setChecked(prefs.value(QStringLiteral("reconnect")).toBool());
    m_connCheckerCheck->setChecked(prefs.value(QStringLiteral("connectionChecker")).toBool(false));
    m_connCheckerUrlEdit->setText(prefs.value(QStringLiteral("connectionCheckerUrl")).toString());
    m_overheadCheck->setChecked(prefs.value(QStringLiteral("showOverhead")).toBool());
    m_kadEnabledCheck->setChecked(prefs.value(QStringLiteral("kadEnabled")).toBool());
    m_ed2kEnabledCheck->setChecked(prefs.value(QStringLiteral("networkED2K")).toBool());
    m_ipv6PrivacyAddressCheck->setChecked(
        prefs.value(QStringLiteral("ipv6UsePrivacyAddress")).toBool(false));

    // Server page
    m_safeServerConnectCheck->setChecked(prefs.value(QStringLiteral("safeServerConnect")).toBool());
    m_natTraversalCheck->setChecked(prefs.value(QStringLiteral("natTraversal")).toBool(true));
    m_natDialUnlistedCheck->setChecked(prefs.value(QStringLiteral("natDialUnlistedServers")).toBool(true));
    m_natDialUnlistedCheck->setEnabled(m_natTraversalCheck->isChecked());
    m_autoConnectStaticOnlyCheck->setChecked(prefs.value(QStringLiteral("autoConnectStaticOnly")).toBool());
    m_useServerPrioritiesCheck->setChecked(prefs.value(QStringLiteral("useServerPriorities")).toBool());
    m_addServersFromServerCheck->setChecked(prefs.value(QStringLiteral("addServersFromServer")).toBool());
    m_useUserSortedServerListCheck->setChecked(prefs.value(QStringLiteral("useUserSortedServerList")).toBool());
    m_addServersFromClientsCheck->setChecked(prefs.value(QStringLiteral("addServersFromClients")).toBool());
    m_deadServerRetriesSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("deadServerRetries")).toInteger(20)));
    m_removeDeadServersCheck->setChecked(prefs.value(QStringLiteral("removeDeadServers")).toBool(true));
    m_globalSearchMaxFilesSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("globalSearchMaxFiles")).toInteger(2000)));
    m_autoUpdateServerListCheck->setChecked(prefs.value(QStringLiteral("autoUpdateServerList")).toBool());
    m_serverListURLs = Preferences::rpcUrlList(prefs.value(QStringLiteral("serverListURLs")));
    if (m_serverListURLs.isEmpty())
        m_serverListURLs = Preferences::defaultServerListURLs();
    m_smartLowIdCheck->setChecked(prefs.value(QStringLiteral("smartLowIdCheck")).toBool(true));
    m_serverPreferIPv6Check->setChecked(prefs.value(QStringLiteral("serverPreferIPv6")).toBool(true));
    m_reachabilityWatchCheck->setChecked(prefs.value(QStringLiteral("reachabilityWatch")).toBool(false));
    m_manualHighPrioCheck->setChecked(prefs.value(QStringLiteral("manualServerHighPriority")).toBool());

    // Proxy page
    auto proxyType = static_cast<int>(prefs.value(QStringLiteral("proxyType")).toInteger(0));
    bool proxyOn = (proxyType != 0);
    m_proxyEnableCheck->setChecked(proxyOn);
    m_proxyTypeCombo->setCurrentIndex(proxyType);
    m_proxyHostEdit->setText(prefs.value(QStringLiteral("proxyHost")).toString());
    m_proxyPortSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("proxyPort")).toInteger(1080)));
    bool authOn = prefs.value(QStringLiteral("proxyEnablePassword")).toBool();
    m_proxyAuthCheck->setChecked(authOn);
    m_proxyUserEdit->setText(prefs.value(QStringLiteral("proxyUser")).toString());
    m_proxyPasswordEdit->setText(prefs.value(QStringLiteral("proxyPassword")).toString());
    m_proxyUsenetCheck->setChecked(prefs.value(QStringLiteral("usenetUseProxy")).toBool(true));
    {
        QStringList dohCustom;
        for (const QCborValue& v : prefs.value(QStringLiteral("proxyDohUrls")).toArray())
            dohCustom << v.toString();
        const QCborValue doh = prefs.value(QStringLiteral("proxyDohUrl"));
        const QSignalBlocker block(m_proxyDohCombo);
        fillProxyDohCombo(doh.isString() ? doh.toString() : defaultDohUrl(), dohCustom);
    }
    m_proxyTypeCombo->setEnabled(proxyOn);
    m_proxyHostEdit->setEnabled(proxyOn);
    m_proxyPortSpin->setEnabled(proxyOn);
    m_proxyAuthCheck->setEnabled(proxyOn);
    m_proxyUserEdit->setEnabled(proxyOn && authOn);
    m_proxyPasswordEdit->setEnabled(proxyOn && authOn);
    m_proxyUsenetCheck->setEnabled(proxyOn);
    m_proxyDohLabel->setEnabled(proxyOn);
    m_proxyDohCombo->setEnabled(proxyOn);
    updateProxyDohRemoveButton();

    // Directories page
    m_incomingDirEdit->setText(prefs.value(QStringLiteral("incomingDir")).toString());
    QStringList tempDirs;
    for (const auto& item : prefs.value(QStringLiteral("tempDirs")).toArray())
        tempDirs.append(item.toString());
    if (!tempDirs.isEmpty())
        setTempDirRows(tempDirs);
    QStringList sharedPaths;
    for (const auto& item : prefs.value(QStringLiteral("sharedDirs")).toArray())
        sharedPaths.append(item.toString());
    setSharedDirsChecked(sharedPaths);

    // Files page (daemon-side)
    m_addFilesPausedCheck->setChecked(prefs.value(QStringLiteral("addNewFilesPaused")).toBool());
    m_saveLoadSourcesCheck->setChecked(
        prefs.value(QStringLiteral("useSaveLoadSources")).toBool(true));
    m_autoSharedFilesPrioCheck->setChecked(prefs.value(QStringLiteral("autoSharedFilesPriority")).toBool(true));
    m_autoDownloadPrioCheck->setChecked(prefs.value(QStringLiteral("autoDownloadPriority")).toBool(true));
    m_transferFullChunksCheck->setChecked(prefs.value(QStringLiteral("transferFullChunks")).toBool(true));
    m_previewPrioCheck->setChecked(prefs.value(QStringLiteral("previewPrio")).toBool());
    m_downloadSeekingCheck->setChecked(prefs.value(QStringLiteral("downloadSeeking")).toBool());
    m_previewSkipsGapsCheck->setChecked(prefs.value(QStringLiteral("previewSkipsGaps")).toBool(true));
    bool startNext = prefs.value(QStringLiteral("startNextPausedFile")).toBool();
    m_startNextPausedCheck->setChecked(startNext);
    m_preferSameCatCheck->setEnabled(startNext);
    m_onlySameCatCheck->setEnabled(startNext);
    m_preferSameCatCheck->setChecked(prefs.value(QStringLiteral("startNextPausedFileSameCat")).toBool());
    m_onlySameCatCheck->setChecked(prefs.value(QStringLiteral("startNextPausedFileOnlySameCat")).toBool());
    m_rememberDownloadedCheck->setChecked(prefs.value(QStringLiteral("rememberDownloadedFiles")).toBool(true));
    m_rememberCancelledCheck->setChecked(prefs.value(QStringLiteral("rememberCancelledFiles")).toBool(true));
    m_autoRenameMajorityCheck->setChecked(prefs.value(QStringLiteral("autoRenameToMajorityName")).toBool(false));
    m_watchSharedDirsCheck->setChecked(prefs.value(QStringLiteral("watchSharedDirs")).toBool(true));
    m_sharedDirsPollSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("sharedDirsPollMinutes")).toInteger(5)));
    m_sharedDirsPollSpin->setEnabled(m_watchSharedDirsCheck->isChecked());
    m_seenFileIndexCheck->setChecked(prefs.value(QStringLiteral("seenFileIndex")).toBool(true));
    {
        QStringList pws;
        for (const QCborValue& v : prefs.value(QStringLiteral("archivePasswords")).toArray())
            pws.append(v.toString());
        const QSignalBlocker block(m_archivePasswordsEdit);
        m_archivePasswordsEdit->setPlainText(pws.join(QLatin1Char('\n')));
    }
    m_archiveRecursiveCheck->setChecked(
        prefs.value(QStringLiteral("archiveRecursiveExtract")).toBool(true));
    {
        QStringList exts;
        for (const QCborValue& v : prefs.value(QStringLiteral("skippedShareExtensions")).toArray())
            exts.append(v.toString());
        const QSignalBlocker block(m_skippedShareExtsEdit);
        m_skippedShareExtsEdit->setText(exts.join(u' '));
    }

    // Notifications page (daemon-side)
    m_notifyLogCheck->setChecked(prefs.value(QStringLiteral("notifyOnLog")).toBool());
    m_notifyChatCheck->setChecked(prefs.value(QStringLiteral("notifyOnChat")).toBool());
    m_notifyChatMsgCheck->setChecked(prefs.value(QStringLiteral("notifyOnChatMsg")).toBool());
    m_notifyChatMsgCheck->setEnabled(m_notifyChatCheck->isChecked());
    m_notifyDownloadAddedCheck->setChecked(prefs.value(QStringLiteral("notifyOnDownloadAdded")).toBool());
    m_notifyDownloadFinishedCheck->setChecked(prefs.value(QStringLiteral("notifyOnDownloadFinished")).toBool());
    m_notifyOpenFinishedCheck->setChecked(prefs.value(QStringLiteral("notifyOpenFinishedOnClick")).toBool());
    m_notifyOpenFinishedCheck->setEnabled(m_notifyDownloadFinishedCheck->isChecked());
    m_notifyNewVersionCheck->setChecked(prefs.value(QStringLiteral("notifyOnNewVersion")).toBool());
    m_notifyUrgentCheck->setChecked(prefs.value(QStringLiteral("notifyOnUrgent")).toBool());
    m_emailEnabledCheck->setChecked(prefs.value(QStringLiteral("notifyEmailEnabled")).toBool());
    m_smtpServer = prefs.value(QStringLiteral("notifyEmailSmtpServer")).toString();
    m_smtpPort = static_cast<int>(prefs.value(QStringLiteral("notifyEmailSmtpPort")).toInteger(25));
    m_smtpAuth = static_cast<int>(prefs.value(QStringLiteral("notifyEmailSmtpAuth")).toInteger(0));
    m_smtpSecurity = static_cast<int>(prefs.value(QStringLiteral("notifyEmailSmtpSecurity")).toInteger(0));
    m_smtpUser = prefs.value(QStringLiteral("notifyEmailSmtpUser")).toString();
    m_smtpPassword = prefs.value(QStringLiteral("notifyEmailSmtpPassword")).toString();
    m_emailRecipientEdit->setText(prefs.value(QStringLiteral("notifyEmailRecipient")).toString());
    m_emailSenderEdit->setText(prefs.value(QStringLiteral("notifyEmailSender")).toString());
    bool emailOn = m_emailEnabledCheck->isChecked();
    m_smtpServerBtn->setEnabled(emailOn);
    m_emailRecipientEdit->setEnabled(emailOn);
    m_emailSenderEdit->setEnabled(emailOn);

    // Messages and Comments page (daemon-side)
    m_msgFriendsOnlyCheck->setChecked(prefs.value(QStringLiteral("msgOnlyFriends")).toBool());
    m_chatRoomPrivateCheck->setChecked(prefs.value(QStringLiteral("chatRoomPrivateMessages")).toBool());
    bool spamOn = prefs.value(QStringLiteral("enableSpamFilter")).toBool();
    m_advancedSpamFilterCheck->setChecked(spamOn);
    m_requireCaptchaCheck->setChecked(prefs.value(QStringLiteral("useChatCaptchas")).toBool());
    m_requireCaptchaCheck->setEnabled(spamOn);
    m_messageFilterEdit->setText(prefs.value(QStringLiteral("messageFilter")).toString());
    m_commentFilterEdit->setText(prefs.value(QStringLiteral("commentFilter")).toString());

    // Security page (daemon-side)
    m_ipFilterEnabledCheck->setChecked(prefs.value(QStringLiteral("ipFilterEnabled")).toBool(true));
    m_filterServersByIPCheck->setChecked(prefs.value(QStringLiteral("filterServerByIP")).toBool());
    m_ipFilterLevelSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("ipFilterLevel")).toInteger(127)));
    m_viewSharedGroup->button(static_cast<int>(prefs.value(QStringLiteral("viewSharedFilesAccess")).toInteger(1)))->setChecked(true);
    m_ed3kBrowseGroup->button(static_cast<int>(std::clamp<qint64>(prefs.value(QStringLiteral("ed3kBrowseAccess")).toInteger(1), 0, 2)))->setChecked(true);
    m_ed3kBrowseAnonCheck->setChecked(prefs.value(QStringLiteral("ed3kBrowseAnon")).toBool(false));
    bool cryptSupported = prefs.value(QStringLiteral("cryptLayerSupported")).toBool(true);
    bool cryptRequested = prefs.value(QStringLiteral("cryptLayerRequested")).toBool(true);
    bool cryptRequired  = prefs.value(QStringLiteral("cryptLayerRequired")).toBool();
    m_cryptLayerDisableCheck->setChecked(!cryptSupported);
    m_cryptLayerRequestedCheck->setChecked(cryptRequested);
    m_cryptLayerRequestedCheck->setEnabled(cryptSupported);
    m_cryptLayerRequiredCheck->setChecked(cryptRequired);
    m_cryptLayerRequiredCheck->setEnabled(cryptSupported && cryptRequested);
    m_natTraversalStrictObfuscationCheck->setChecked(
        prefs.value(QStringLiteral("natTraversalStrictObfuscation")).toBool());
    m_natTraversalStrictObfuscationCheck->setEnabled(cryptSupported);
    m_useSecureIdentCheck->setChecked(prefs.value(QStringLiteral("useSecureIdent")).toBool(true));
    m_enableSearchResultFilterCheck->setChecked(prefs.value(QStringLiteral("enableSearchResultFilter")).toBool(true));
    {
        const bool on = prefs.value(QStringLiteral("antiLeecher")).toBool(true);
        m_antiLeecherCheck->setChecked(on);
        m_antiLeecherLevelCombo->setCurrentIndex(
            std::clamp(static_cast<int>(prefs.value(QStringLiteral("antiLeecherLevel")).toInteger()), 0, 2));
        m_antiLeecherLevelCombo->setEnabled(on);
        const qint64 dlpVersion = prefs.value(QStringLiteral("antiLeecherDlpVersion")).toInteger();
        m_antiLeecherStatusLabel->setText(dlpVersion > 0
            ? tr("specialdlp loaded, DLP v%1").arg(dlpVersion)
            : tr("specialdlp library not found, checks are inactive"));
        m_clientAnalyzerCheck->setChecked(prefs.value(QStringLiteral("clientAnalyzer")).toBool(false));
    }
    {
        // An older daemon's map has no default: never show an empty field.
        const QString url = prefs.value(QStringLiteral("ipFilterUpdateUrl")).toString().trimmed();
        m_ipFilterUpdateUrlEdit->setText(
            url.isEmpty() ? QString(Preferences::kDefaultIpFilterUpdateUrl) : url);
    }
    m_ipFilterAutoUpdateCheck->setChecked(prefs.value(QStringLiteral("ipFilterAutoUpdate")).toBool(false));
    m_ipFilterUpdateDaysSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("ipFilterUpdateDays")).toInteger(1)));
    m_ipFilterUpdateDaysSpin->setEnabled(m_ipFilterAutoUpdateCheck->isChecked());
    if (const int idx = m_geoIpSourceCombo->findData(
            static_cast<int>(prefs.value(QStringLiteral("geoIpSource")).toInteger(0)));
        idx >= 0)
        m_geoIpSourceCombo->setCurrentIndex(idx);
    m_geoIpAccountEdit->setText(prefs.value(QStringLiteral("geoIpAccountId")).toString());
    m_geoIpLicenseEdit->setText(prefs.value(QStringLiteral("geoIpLicenseKey")).toString());
    m_geoIpAutoUpdateCheck->setChecked(prefs.value(QStringLiteral("geoIpAutoUpdate")).toBool(true));
    requestGeoIpStatus();

    // Usenet page
    m_usenetEnabledCheck->setChecked(prefs.value(QStringLiteral("usenetEnabled")).toBool(false));
    m_usenetSingleCheck->setChecked(prefs.value(QStringLiteral("usenetSingleTransfer")).toBool(false));
    m_usenetRetrySpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("usenetRetryIntervalSeconds")).toInteger(60)));
    m_usenetShareSpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("usenetDownloadSharePercent")).toInteger(50)));
    m_usenetMaxDownSpin->setValue(int(prefs.value(QStringLiteral("usenetMaxDownloadKb")).toInteger(0)));
    m_usenetPar2Check->setChecked(
        prefs.value(QStringLiteral("usenetPar2Repair")).toBool(true));
    m_usenetRenameCheck->setChecked(
        prefs.value(QStringLiteral("usenetPar2RenameFiles")).toBool(true));
    m_usenetUnpackCheck->setChecked(
        prefs.value(QStringLiteral("usenetUnpack")).toBool(true));
    m_usenetCleanupCheck->setChecked(
        prefs.value(QStringLiteral("usenetCleanupAfterUnpack")).toBool(true));
    m_usenetDirectUnpackCheck->setChecked(
        prefs.value(QStringLiteral("usenetDirectUnpack")).toBool(true));
    m_usenetEncryptedPreviewCheck->setChecked(
        prefs.value(QStringLiteral("usenetEncryptedPreview")).toBool(true));
    m_usenetUnpackerEdit->setText(
        prefs.value(QStringLiteral("usenetExternalUnpacker")).toString());
    m_usenetSfvCheck->setChecked(prefs.value(QStringLiteral("usenetSfvCheck")).toBool(true));
    m_usenetDirectCheck->setChecked(prefs.value(QStringLiteral("usenetDirect")).toBool(false));
    m_usenetShareCheck->setChecked(prefs.value(QStringLiteral("usenetShareFiles")).toBool(true));
    m_usenetUnrepairableCombo->setCurrentIndex(
        int(prefs.value(QStringLiteral("usenetUnrepairableAction")).toInteger(1)));
    m_usenetDeobfuscateCheck->setChecked(
        prefs.value(QStringLiteral("usenetDeobfuscateNames")).toBool(true));
    m_usenetPropagationSpin->setValue(
        int(prefs.value(QStringLiteral("usenetPropagationDelayMinutes")).toInteger(0)));
    m_usenetEpisodeDupesCombo->setCurrentIndex(
        int(prefs.value(QStringLiteral("usenetEpisodeDupes")).toInteger(0)));
    m_usenetRetryOtherNzbCheck->setChecked(
        prefs.value(QStringLiteral("usenetRetryOtherNzb")).toBool(false));
    m_usenetUnwantedCombo->setCurrentIndex(
        int(prefs.value(QStringLiteral("usenetUnwantedAction")).toInteger(1)));
    // An older daemon sends no key; empty would read as "check off".
    m_usenetUnwantedEdit->setText(
        prefs.contains(QStringLiteral("usenetUnwantedExtensions"))
            ? prefs.value(QStringLiteral("usenetUnwantedExtensions")).toString()
            : QString(Preferences::kDefaultUsenetUnwantedExtensions));
    m_usenetUnwantedEdit->setEnabled(m_usenetUnwantedCombo->currentIndex() > 0);
    m_usenetHealthCombo->setCurrentIndex(
        int(prefs.value(QStringLiteral("usenetHealthCheck")).toInteger(1)));
    m_usenetHealthMinSpin->setValue(
        int(prefs.value(QStringLiteral("usenetHealthMinPercent")).toInteger(95)));
    if (m_usenetAutoPausedCheck) {
        m_usenetAutoPausedCheck->setChecked(
            prefs.value(QStringLiteral("usenetAutoAddPaused")).toBool(false));
    }
    if (m_usenetSelectedFileOnlyCheck) {
        m_usenetSelectedFileOnlyCheck->setChecked(
            prefs.value(QStringLiteral("usenetMetaSelectedFileOnly")).toBool(true));
    }
    if (m_usenetWatchDirEdit)
        m_usenetWatchDirEdit->setText(prefs.value(QStringLiteral("usenetWatchDir")).toString());
    if (m_usenetDownloadDirEdit)
        m_usenetDownloadDirEdit->setText(prefs.value(QStringLiteral("usenetDownloadDir")).toString());
#ifdef Q_OS_MACOS
    // the live default app, not a stored setting: Finder's "Change All…" shows here too
    m_claimedTypes = gui::FileAssociation::claimedTypes();
    if (m_associateNzbCheck)
        m_associateNzbCheck->setChecked(m_claimedTypes.nzb);
    if (m_associateTorrentCheck)
        m_associateTorrentCheck->setChecked(m_claimedTypes.torrent);
    if (m_associateEd2kCheck)
        m_associateEd2kCheck->setChecked(m_claimedTypes.ed2k);
    if (QCheckBox* dlc = m_ed3kPages->associateDlcCheck()) {
        const QSignalBlocker block(dlc);
        dlc->setChecked(m_claimedTypes.dlc);
    }
    m_addLinksDirectCheck->setEnabled(m_claimedTypes.ed2k || m_claimedTypes.torrent);
#else
    // the switch, unless another program took the type since (it shows off then)
    m_claimedTypes = shownFileTypes();
    if (m_associateNzbCheck)
        m_associateNzbCheck->setChecked(m_claimedTypes.nzb);
    if (m_associateTorrentCheck)
        m_associateTorrentCheck->setChecked(m_claimedTypes.torrent);
    if (QCheckBox* dlc = m_ed3kPages->associateDlcCheck()) {
        const QSignalBlocker block(dlc);
        dlc->setChecked(m_claimedTypes.dlc);
    }
    m_portableCheck->setChecked(theUiState.portableMode());
#endif
    m_addLinksDirectCheck->setChecked(theUiState.addLinksWithoutConfirm());
    m_knownLinkPopupCheck->setChecked(theUiState.knownLinkPopup());
    if (QCheckBox* cnl = m_ed3kPages->clickNLoadCheck()) {
        const QSignalBlocker block(cnl);
        cnl->setChecked(theUiState.clickNLoad());
    }
    if (QCheckBox* renew = m_ed3kPages->hosterRenewCheck()) {
        const QSignalBlocker block(renew);
        renew->setChecked(theUiState.hosterRenewAsk());
    }
    m_usenetHealthMinSpin->setEnabled(m_usenetHealthCombo->currentIndex() > 0);
    m_usenetCleanupCheck->setEnabled(m_usenetUnpackCheck->isChecked());
    m_usenetDirectUnpackCheck->setEnabled(m_usenetUnpackCheck->isChecked());
    m_usenetEncryptedPreviewCheck->setEnabled(m_usenetUnpackCheck->isChecked());
    updateUsenetEnabledStates();

    // Indexers page
    m_indexerLimitSpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("indexerResultLimit")).toInteger(100)));
    m_indexerPagesSpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("indexerMaxPages")).toInteger(3)));
    m_indexerTimeoutSpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("indexerTimeoutSeconds")).toInteger(30)));
    m_indexerCapsRefreshSpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("indexerCapsRefreshDays")).toInteger(7)));
    m_feedEnhanceCheck->setChecked(prefs.value(QStringLiteral("indexerEnhanceFeed")).toBool(true));
    m_feedFileLinksCheck->setChecked(prefs.value(QStringLiteral("indexerFeedFileLinks")).toBool(true));

#ifdef EMULE_HAVE_BITTORRENT
    // BitTorrent page. Defaults stand in for an older daemon without the keys.
    m_btEnabledCheck->setChecked(prefs.value(QStringLiteral("btEnabled")).toBool(true));
    m_btSingleCheck->setChecked(prefs.value(QStringLiteral("btSingleTransfer")).toBool(false));
    m_btPeersCheck->setChecked(prefs.value(QStringLiteral("btPeersInTransfers")).toBool(false));
    m_btPortSpin->setValue(int(prefs.value(QStringLiteral("btListenPort"))
                                   .toInteger(Preferences::kDefaultBtListenPort)));
    m_btDownloadDirEdit->setText(prefs.value(QStringLiteral("btDownloadDir")).toString());
    m_btStopAfterMetadataCheck->setChecked(prefs.value(QStringLiteral("btStopAfterMetadata")).toBool(false));
    m_btDefaultTrackers = Preferences::rpcUrlList(prefs.value(QStringLiteral("btDefaultTrackers")));
    updateBtDefaultTrackersLabel();
    m_btWatchDirEdit->setText(prefs.value(QStringLiteral("btWatchDir")).toString());
    if (auto* r = m_btShareGroup->button(int(prefs.value(QStringLiteral("btShareMode")).toInteger(2))))
        r->setChecked(true);
    m_btSelectedFileOnlyCheck->setChecked(prefs.value(QStringLiteral("btMetaSelectedFileOnly")).toBool(true));
    m_btMaxDownSpin->setValue(int(prefs.value(QStringLiteral("btMaxDownloadKb")).toInteger(0)));
    m_btMaxUpSpin->setValue(int(prefs.value(QStringLiteral("btMaxUploadKb")).toInteger(0)));
    m_btDhtCheck->setChecked(prefs.value(QStringLiteral("btDht")).toBool(true));
    m_btLsdCheck->setChecked(prefs.value(QStringLiteral("btLsd")).toBool(true));
    m_btPexCheck->setChecked(prefs.value(QStringLiteral("btPex")).toBool(true));
    m_btAnnounceToAllCheck->setChecked(prefs.value(QStringLiteral("btAnnounceToAll")).toBool(false));
    m_btEncryptionGroup->button(
        std::clamp(int(prefs.value(QStringLiteral("btEncryption")).toInteger(0)), 0, 2))->setChecked(true);
    m_btMaxActiveDownSpin->setValue(
        int(prefs.value(QStringLiteral("btMaxActiveDownloads")).toInteger(3)));
    m_btMaxActiveSeedSpin->setValue(
        int(prefs.value(QStringLiteral("btMaxActiveSeeds")).toInteger(5)));
    m_btSeedRatioSpin->setValue(
        double(prefs.value(QStringLiteral("btSeedRatioPercent")).toInteger(100)) / 100.0);
    m_btSeedTimeSpin->setValue(
        int(prefs.value(QStringLiteral("btSeedTimeLimitMinutes")).toInteger(0)));
    m_btSeedMinSeedsSpin->setValue(int(prefs.value(QStringLiteral("btSeedMinSeeds")).toInteger(0)));
    m_btPortMappingCheck->setChecked(prefs.value(QStringLiteral("btPortMapping")).toBool(true));
    m_btI2pPage->load(prefs);
    m_btSecurityPage->load(prefs);
#endif
    m_integrationsPage->load(prefs);
    m_uploadsPage->load(prefs);
    m_automationPage->load(prefs);
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    m_hosterUploadPage->load(prefs);
#endif
#ifdef EMULE_HAVE_BITTORRENT
    m_btMaxConnSpin->setValue(int(prefs.value(QStringLiteral("btMaxConnections"))
                                      .toInteger(Preferences::kDefaultBtMaxConnections)));
    m_btMaxConnPerTorrentSpin->setValue(
        int(prefs.value(QStringLiteral("btMaxConnectionsPerTorrent"))
                .toInteger(Preferences::kDefaultBtMaxConnectionsPerTorrent)));
    m_btMaxUploadsSpin->setValue(int(prefs.value(QStringLiteral("btMaxUploads"))
                                         .toInteger(Preferences::kDefaultBtMaxUploads)));
    m_btMaxUploadsPerTorrentSpin->setValue(
        int(prefs.value(QStringLiteral("btMaxUploadsPerTorrent"))
                .toInteger(Preferences::kDefaultBtMaxUploadsPerTorrent)));
    m_btDownShareSpin->setValue(int(prefs.value(QStringLiteral("btDownloadSharePercent"))
                                        .toInteger(Preferences::kDefaultBtSharePercent)));
    m_btUpShareSpin->setValue(int(prefs.value(QStringLiteral("btUploadSharePercent"))
                                      .toInteger(Preferences::kDefaultBtSharePercent)));
    // The label too: valueChanged stays quiet when nothing moved
    updateBtGlobalLimits();
#endif

    // Web Interface page
    m_webEnabledCheck->setChecked(prefs.value(QStringLiteral("webServerEnabled")).toBool());
    m_webRestApiCheck->setChecked(prefs.value(QStringLiteral("webServerRestApiEnabled")).toBool());
    m_webMcpCheck->setChecked(prefs.value(QStringLiteral("webServerMcpEnabled")).toBool());
    m_webMcpReadOnlyCheck->setChecked(prefs.value(QStringLiteral("webServerMcpReadOnly")).toBool());
    m_webPlaygroundCheck->setChecked(prefs.value(QStringLiteral("webServerWebsitePlayground")).toBool());
    m_webGzipCheck->setChecked(prefs.value(QStringLiteral("webServerGzipEnabled")).toBool(true));
    m_webUPnPCheck->setChecked(prefs.value(QStringLiteral("webServerUPnP")).toBool());
    m_webPortSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("webServerPort")).toInteger(4711)));
    m_webTemplateEdit->setText(prefs.value(QStringLiteral("webServerTemplatePath")).toString());
    if (m_webTemplateEdit->text().isEmpty())
        m_webTemplateEdit->setPlaceholderText(AppConfig::configDir() + QStringLiteral("/eMule.tmpl"));
    m_webSessionTimeoutSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("webServerSessionTimeout")).toInteger(5)));
    m_webHttpsCheck->setChecked(prefs.value(QStringLiteral("webServerHttpsEnabled")).toBool());
    m_webCertEdit->setText(prefs.value(QStringLiteral("webServerCertPath")).toString());
    m_webKeyEdit->setText(prefs.value(QStringLiteral("webServerKeyPath")).toString());
    m_webApiKeyEdit->setText(prefs.value(QStringLiteral("webServerApiKey")).toString());
    showComboSelection(m_webListenCombo, prefs.value(QStringLiteral("webServerListenAddress")).toString());
    m_webAdminHiLevCheck->setChecked(prefs.value(QStringLiteral("webServerAdminAllowHiLevFunc")).toBool());
    m_webGuestEnabledCheck->setChecked(prefs.value(QStringLiteral("webServerGuestEnabled")).toBool());
    updateWebEnabledStates();

    // Statistics page
    m_statsGraphUpdateSlider->setValue(static_cast<int>(prefs.value(QStringLiteral("graphsUpdateSec")).toInteger(3)));
    m_statsAvgTimeSlider->setValue(static_cast<int>(prefs.value(QStringLiteral("statsAverageMinutes")).toInteger(5)));
    m_statsFillGraphsCheck->setChecked(prefs.value(QStringLiteral("fillGraphs")).toBool());
    m_statsYScaleSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("statsConnectionsMax")).toInteger(100)));
    {
        auto ratio = static_cast<uint32_t>(prefs.value(QStringLiteral("statsConnectionsRatio")).toInteger(3));
        static constexpr int ratioValues[] = {1, 2, 3, 4, 5, 10, 20};
        int ratioIdx = 2;
        for (int ri = 0; ri < 7; ++ri) {
            if (static_cast<uint32_t>(ratioValues[ri]) == ratio) { ratioIdx = ri; break; }
        }
        m_statsRatioCombo->setCurrentIndex(ratioIdx);
    }
    m_statsTreeUpdateSlider->setValue(static_cast<int>(prefs.value(QStringLiteral("statsUpdateSec")).toInteger(5)));

    // Extended page
    m_maxConPerFiveSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("maxConsPerFive")).toInteger(40)));
    m_maxHalfOpenSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("maxHalfConnections")).toInteger(50)));
    m_maxServedBuddiesSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("maxServedBuddies")).toInteger(0)));
    m_serverKeepAliveSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("serverKeepAliveTimeout")).toInteger(0)) / 60000);
    m_useCreditSystemCheck->setChecked(prefs.value(QStringLiteral("useCreditSystem")).toBool(true));
    // toBool(true), not bare toBool(): the default is on, and an older daemon that does not
    // send the key at all must not read back as "user turned it off".
    m_rememberUploadQueueCheck->setChecked(
        prefs.value(QStringLiteral("rememberUploadQueue")).toBool(true));
    m_filterLANIPsCheck->setChecked(prefs.value(QStringLiteral("filterLANIPs")).toBool(true));
    m_disableEd2kCheck->setChecked(prefs.value(QStringLiteral("disableEd2k")).toBool());
    m_showExtControlsCheck->setChecked(prefs.value(QStringLiteral("showExtControls")).toBool(false));
    m_a4afSaveCpuCheck->setChecked(prefs.value(QStringLiteral("a4afSaveCpu")).toBool());
    m_disableArchPreviewCheck->setChecked(!prefs.value(QStringLiteral("autoArchivePreviewStart")).toBool(true));
    m_ed2kHostnameEdit->setText(prefs.value(QStringLiteral("ed2kHostname")).toString());
    m_ed2kLinkAdvertiseIPv6Check->setChecked(
        prefs.value(QStringLiteral("ed2kLinkAdvertiseIPv6")).toBool(true));
    bool diskCheck = prefs.value(QStringLiteral("checkDiskspace")).toBool();
    m_checkDiskspaceCheck->setChecked(diskCheck);
    m_minFreeDiskSpaceSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("minFreeDiskSpace")).toInteger(20971520)) / (1024 * 1024));
    m_minFreeDiskSpaceSpin->setEnabled(diskCheck);
    m_hashingDiskLoadSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("hashingDiskLoad")).toInteger(80)));
    if (auto* btn = m_commitFilesGroup->button(static_cast<int>(prefs.value(QStringLiteral("commitFiles")).toInteger(1))))
        btn->setChecked(true);
    if (auto* btn = m_extractMetaDataGroup->button(static_cast<int>(prefs.value(QStringLiteral("extractMetaData")).toInteger(1))))
        btn->setChecked(true);
    m_logToDiskCoreCheck->setChecked(prefs.value(QStringLiteral("logToDiskCore")).toBool());
    m_logToDiskGuiCheck->setChecked(prefs.value(QStringLiteral("logToDiskGui")).toBool());
    bool verboseOn = prefs.value(QStringLiteral("verbose")).toBool(true);
    m_verboseCheck->setChecked(verboseOn);
    m_logSourceExchangeCheck->setChecked(prefs.value(QStringLiteral("logSourceExchange")).toBool());
    m_logSourceExchangeCheck->setEnabled(verboseOn);
    // Independent channel — stays enabled regardless of the verbose master toggle.
    m_serverVerboseCheck->setChecked(prefs.value(QStringLiteral("serverVerboseLog")).toBool());
    m_btVerboseCheck->setChecked(prefs.value(QStringLiteral("btVerboseLog")).toBool());
    m_btPeerConnectCheck->setChecked(prefs.value(QStringLiteral("btPeerConnectLog")).toBool());
    m_btPeerConnectCheck->setEnabled(m_btVerboseCheck->isChecked());
    m_hosterVerboseCheck->setChecked(prefs.value(QStringLiteral("hosterVerboseLog")).toBool());
    m_ed3kVerboseCheck->setChecked(prefs.value(QStringLiteral("ed3kVerboseLog")).toBool());
    m_usenetVerboseCheck->setChecked(prefs.value(QStringLiteral("usenetVerboseLog")).toBool());
    m_sharedFilesVerboseCheck->setChecked(prefs.value(QStringLiteral("sharedFilesVerboseLog")).toBool());
    m_ussVerboseCheck->setChecked(prefs.value(QStringLiteral("ussVerboseLog")).toBool());
    m_logBannedClientsCheck->setChecked(prefs.value(QStringLiteral("logBannedClients")).toBool(true));
    m_logBannedClientsCheck->setEnabled(verboseOn);
    m_logRatingDescCheck->setChecked(prefs.value(QStringLiteral("logRatingDescReceived")).toBool(true));
    m_logRatingDescCheck->setEnabled(verboseOn);
    m_logSecureIdentCheck->setChecked(prefs.value(QStringLiteral("logSecureIdent")).toBool(true));
    m_logSecureIdentCheck->setEnabled(verboseOn);
    m_logFilteredIPsCheck->setChecked(prefs.value(QStringLiteral("logFilteredIPs")).toBool(true));
    m_logFilteredIPsCheck->setEnabled(verboseOn);
    m_logFileSavingCheck->setChecked(prefs.value(QStringLiteral("logFileSaving")).toBool());
    m_logFileSavingCheck->setEnabled(verboseOn);
    m_logA4AFCheck->setChecked(prefs.value(QStringLiteral("logA4AF")).toBool());
    m_logA4AFCheck->setEnabled(verboseOn);
    m_logUlDlEventsCheck->setChecked(prefs.value(QStringLiteral("logUlDlEvents")).toBool(true));
    m_logUlDlEventsCheck->setEnabled(verboseOn);
    m_logRawSocketPacketsCheck->setChecked(prefs.value(QStringLiteral("logRawSocketPackets")).toBool());
    m_logRawSocketPacketsCheck->setEnabled(verboseOn);
    m_logMemoryUsageCheck->setChecked(prefs.value(QStringLiteral("logMemoryUsage")).toBool());
    m_logMemoryUsageCheck->setEnabled(verboseOn);
    m_logWebServerCheck->setChecked(prefs.value(QStringLiteral("logWebServer")).toBool());
    m_logWebServerCheck->setEnabled(verboseOn);
    m_logPublicIPCheck->setChecked(prefs.value(QStringLiteral("logPublicIP")).toBool());
    m_logFakeCheckSharedCheck->setChecked(prefs.value(QStringLiteral("logFakeCheckShared")).toBool());
    m_startCoreWithConsoleCheck->setChecked(prefs.value(QStringLiteral("startCoreWithConsole")).toBool());
    // USS
    bool ussOn = prefs.value(QStringLiteral("dynUpEnabled")).toBool();
    m_dynUpEnabledCheck->setChecked(ussOn);
    m_dynUpPingToleranceSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("dynUpPingTolerance")).toInteger(500)));
    m_dynUpPingToleranceSpin->setEnabled(ussOn);
    m_dynUpMinUploadSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("minUpload")).toInteger(1)));
    m_dynUpMinUploadSpin->setEnabled(ussOn);
    m_dynUpPingToleranceMsSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("dynUpPingToleranceMs")).toInteger(200)));
    m_dynUpPingToleranceMsSpin->setEnabled(ussOn);
    bool useMs = prefs.value(QStringLiteral("dynUpUseMillisecondPingTolerance")).toBool();
    m_dynUpRadioMs->setChecked(useMs);
    m_dynUpRadioPercent->setChecked(!useMs);
    m_dynUpRadioPercent->setEnabled(ussOn);
    m_dynUpRadioMs->setEnabled(ussOn);
    m_dynUpGoingUpSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("dynUpGoingUpDivider")).toInteger(1000)));
    m_dynUpGoingUpSpin->setEnabled(ussOn);
    m_dynUpGoingDownSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("dynUpGoingDownDivider")).toInteger(1000)));
    m_dynUpGoingDownSpin->setEnabled(ussOn);
    m_dynUpNumPingsSpin->setValue(static_cast<int>(prefs.value(QStringLiteral("dynUpNumberOfPings")).toInteger(1)));
    m_dynUpNumPingsSpin->setEnabled(ussOn);
    m_closeUPnPCheck->setChecked(prefs.value(QStringLiteral("closeUPnPOnExit")).toBool(true));
    const auto mask = static_cast<uint32>(
        prefs.value(QStringLiteral("portMapProtocols")).toInteger(7));
    m_portMapPcpCheck->setChecked((mask & 1u) != 0);
    m_portMapNatPmpCheck->setChecked((mask & 2u) != 0);
    m_portMapUPnPCheck->setChecked((mask & 4u) != 0);
    m_portMapIPv6Check->setChecked(prefs.value(QStringLiteral("portMapIPv6")).toBool(true));
    m_portMapLeaseSpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("portMapLeaseSecs")).toInteger(3600)));
    m_fileBufferSlider->setValue(static_cast<int>(prefs.value(QStringLiteral("fileBufferSize")).toInteger(245760)) / 16384);
    m_queueSizeSlider->setValue(static_cast<int>(prefs.value(QStringLiteral("queueSize")).toInteger(5000)) / 100);
    const auto slotRate = static_cast<int>(prefs.value(QStringLiteral("uploadSlotTargetRate")).toInteger(0));
    // above the slider: kept while the slider stays at its max
    m_slotRateAboveGui = slotRate > static_cast<int>(Preferences::kMaxUploadSlotTargetRateGui)
        ? static_cast<quint32>(slotRate) : 0;
    updateSlotRateRange();
    m_slotRateCheck->setChecked(slotRate > 0);
    if (slotRate > 0)
        m_slotRateSlider->setValue(slotRate);
    updateSlotRateLabel();
    m_underfillSlotsCheck->setChecked(prefs.value(QStringLiteral("uploadUnderfillSlots")).toBool(false));

    m_allocFullFileCheck->setChecked(prefs.value(QStringLiteral("allocFullFile")).toBool());
#ifdef Q_OS_WIN
    m_sparsePartFilesCheck->setChecked(prefs.value(QStringLiteral("sparsePartFiles")).toBool());
    m_resolveShellLinksCheck->setChecked(prefs.value(QStringLiteral("resolveShellLinks")).toBool());
    if (auto* btn = m_multiUserSharingGroup->button(static_cast<int>(prefs.value(QStringLiteral("multiUserSharing")).toInteger(2))))
        btn->setChecked(true);
#endif

    // ed3k group
    m_ed3kPages->load(prefs);
    updateSingleTransferChecks();   // load() keeps the toggles quiet
}

// ---------------------------------------------------------------------------
// Private: fill daemon-owned widgets from local thePrefs (fallback)
// ---------------------------------------------------------------------------

/// Mirror what the wizard just wrote, or the next OK would write the page's stale
/// values back over it.
void OptionsDialog::applyWizardResult(const QCborMap& applied)
{
    const auto has = [&applied](QLatin1StringView key) { return applied.contains(key); };
    const auto number = [&applied](QLatin1StringView key) {
        return static_cast<int>(applied.value(key).toInteger());
    };

    // Not user edits of this dialog: the daemon already has them
    const bool wasLoading = m_loading;
    m_loading = true;

    if (has(QLatin1StringView("maxGraphDownloadRate"))) {
        const int capDown = number(QLatin1StringView("maxGraphDownloadRate"));
        const int capUp = number(QLatin1StringView("maxGraphUploadRate"));
        const int maxDown = number(QLatin1StringView("maxDownload"));
        const int maxUp = number(QLatin1StringView("maxUpload"));
        // Capacity first: it sets the sliders' range
        m_capacityDownloadSpin->setValue(capDown);
        m_capacityUploadSpin->setValue(capUp);
        m_downloadLimitCheck->setChecked(maxDown > 0);
        m_downloadLimitSlider->setEnabled(maxDown > 0);
        m_downloadLimitLabel->setEnabled(maxDown > 0);
        m_downloadLimitSlider->setValue(maxDown > 0 ? maxDown : capDown);
        m_uploadLimitCheck->setChecked(maxUp > 0);
        m_uploadLimitSlider->setEnabled(maxUp > 0);
        m_uploadLimitLabel->setEnabled(maxUp > 0);
        m_uploadLimitSlider->setValue(maxUp > 0 ? maxUp : capUp);
    }

    if (has(QLatin1StringView("port")))
        m_tcpPortSpin->setValue(number(QLatin1StringView("port")));
    if (has(QLatin1StringView("udpPort"))) {
        const int udpPort = number(QLatin1StringView("udpPort"));
        if (udpPort != 0)
            m_udpPortSpin->setValue(udpPort);
        setUdpOff(udpPort == 0);
        if (udpPort != 0 && udpPort == m_tcpPortSpin->value())
            setPortsJoined(true);
    }
    if (has(QLatin1StringView("enableUPnP")))
        m_upnpCheck->setChecked(applied.value(QLatin1StringView("enableUPnP")).toBool());
    if (has(QLatin1StringView("kadEnabled")))
        m_kadEnabledCheck->setChecked(applied.value(QLatin1StringView("kadEnabled")).toBool());
    if (has(QLatin1StringView("networkED2K")))
        m_ed2kEnabledCheck->setChecked(applied.value(QLatin1StringView("networkED2K")).toBool());
    if (has(QLatin1StringView("showExtControls")))
        m_showExtControlsCheck->setChecked(
            applied.value(QLatin1StringView("showExtControls")).toBool());

    m_loading = wasLoading;
    const QHash<QString, QCborValue> shown = settingsByKey(coreSettings());
    for (const QCborValue& key : applied.keys())
        if (const auto it = shown.constFind(key.toString()); it != shown.cend())
            m_savedSettings.insert(it.key(), it.value());
}

void OptionsDialog::fillDisplaySettings(const QCborMap& prefs)
{
    m_depth3DSlider->setValue(
        static_cast<int>(prefs.value(QStringLiteral("depth3D")).toInteger(thePrefs.depth3D())));
    m_tooltipDelaySpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("tooltipDelay")).toInteger(thePrefs.tooltipDelay())));
    m_transferDoubleClickCheck->setChecked(
        prefs.value(QStringLiteral("transferDoubleClick")).toBool(thePrefs.transferDoubleClick()));
    m_showDwlPercentageCheck->setChecked(
        prefs.value(QStringLiteral("showDwlPercentage")).toBool(thePrefs.showDwlPercentage()));
    m_downloadBarModeCombo->setCurrentIndex(
        static_cast<int>(prefs.value(QStringLiteral("downloadBarMode")).toInteger(thePrefs.downloadBarMode())));
    m_simpleUploadBarCheck->setChecked(
        prefs.value(QStringLiteral("simpleUploadBar")).toBool(thePrefs.simpleUploadBar()));
    m_showNetworkNamesCheck->setChecked(
        prefs.value(QStringLiteral("showNetworkNames")).toBool(thePrefs.showNetworkNames()));
    m_showActiveDownloadsBoldCheck->setChecked(
        prefs.value(QStringLiteral("showActiveDownloadsBold")).toBool(thePrefs.showActiveDownloadsBold()));
    m_showRatesInTitleCheck->setChecked(
        prefs.value(QStringLiteral("showRatesInTitle")).toBool(thePrefs.showRatesInTitle()));
    m_showStatusBarFreeSpaceCheck->setChecked(
        prefs.value(QStringLiteral("showStatusBarFreeSpace")).toBool(thePrefs.showStatusBarFreeSpace()));
    m_showStatusBarSessionTotalsCheck->setChecked(
        prefs.value(QStringLiteral("showStatusBarSessionTotals")).toBool(thePrefs.showStatusBarSessionTotals()));
    m_showCatTabInfosCheck->setChecked(
        prefs.value(QStringLiteral("showCatTabInfos")).toBool(thePrefs.showCatTabInfos()));
    m_autoRemoveFinishedCheck->setChecked(
        prefs.value(QStringLiteral("autoRemoveFinishedDownloads")).toBool(thePrefs.autoRemoveFinishedDownloads()));
    m_showTransToolbarCheck->setChecked(
        prefs.value(QStringLiteral("showTransToolbar")).toBool(thePrefs.showTransToolbar()));
    m_showSpeedGraphCheck->setChecked(
        prefs.value(QStringLiteral("showSpeedGraph")).toBool(thePrefs.showSpeedGraph()));
    m_speedGraphTimeSpin->setValue(
        static_cast<int>(prefs.value(QStringLiteral("speedGraphTimeRangeMin")).toInteger(thePrefs.speedGraphTimeRangeMin())));
    m_storeSearchesCheck->setChecked(
        prefs.value(QStringLiteral("storeSearches")).toBool(thePrefs.storeSearches()));
    m_disableKnownClientListCheck->setChecked(
        prefs.value(QStringLiteral("disableKnownClientList")).toBool(thePrefs.disableKnownClientList()));
    m_disableQueueListCheck->setChecked(
        prefs.value(QStringLiteral("disableQueueList")).toBool(thePrefs.disableQueueList()));
    m_useAutoCompletionCheck->setChecked(
        prefs.value(QStringLiteral("useAutoCompletion")).toBool(thePrefs.useAutoCompletion()));
    m_advancedCalcRemainingCheck->setChecked(
        prefs.value(QStringLiteral("useAdvancedCalcRemainingTime")).toBool(thePrefs.useAdvancedCalcRemainingTime()));
    m_autoCleanupFilenamesCheck->setChecked(
        prefs.value(QStringLiteral("autoCleanupFilenames")).toBool(thePrefs.autoCleanupFilenames()));
    m_filenameCleanups = prefs.value(QStringLiteral("filenameCleanups")).toString(thePrefs.filenameCleanups());
    const int categoryTabLimit = static_cast<int>(
        prefs.value(QStringLiteral("categoryTabLimit")).toInteger(thePrefs.categoryTabLimit()));
    m_categoryListCheck->setChecked(categoryTabLimit > 0);
    m_categoryTabLimitSpin->setValue(categoryTabLimit > 0 ? categoryTabLimit : Preferences::kDefaultCategoryTabLimit);
    m_categoryTabLimitSpin->setEnabled(categoryTabLimit > 0);
    m_categoryListGroupsCheck->setChecked(
        prefs.value(QStringLiteral("categoryListGroups")).toBool(thePrefs.categoryListGroups()));
    m_categoryListGroupsCheck->setEnabled(categoryTabLimit > 0);
}

void OptionsDialog::fillDaemonSettingsFromPrefs()
{
    // The same map GetPreferences sends. This used to be a hand-picked subset, so every
    // key after the Files page fell through to fillDaemonSettings' hardcoded fallbacks
    // (a 240 KB file buffer, 20 connections / 5 s) — and the next OK saved them.
    fillDaemonSettings(thePrefs.toIpcMap());
}

// ---------------------------------------------------------------------------
// Private: padlock icon for Security (matches MFC yellow lock)
// ---------------------------------------------------------------------------

QIcon OptionsDialog::makePadlockIcon()
{
    QPixmap pix(24, 24);
    pix.fill(Qt::transparent);
    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing);

    // Shackle (arc)
    QPen shacklePen(QColor(0xB8, 0x86, 0x0B), 2.5);  // dark goldenrod
    p.setPen(shacklePen);
    p.setBrush(Qt::NoBrush);
    p.drawArc(QRectF(6, 2, 12, 12), 0, 180 * 16);

    // Body (rounded rect)
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0xDA, 0xA5, 0x20));  // goldenrod
    p.drawRoundedRect(QRectF(4, 11, 16, 11), 2, 2);

    // Keyhole
    p.setBrush(QColor(0x8B, 0x6D, 0x14));  // darker gold
    p.drawEllipse(QPointF(12, 15), 2, 2);
    p.drawRect(QRectF(11, 16, 2, 3));

    p.end();
    return QIcon(pix);
}

// ---------------------------------------------------------------------------
// updateWebEnabledStates — grey Web Interface sub-controls that have no effect
// for the current selection. The two top-level checkboxes (web UI + REST API)
// are independent and always enabled; neither disables the other.
// ---------------------------------------------------------------------------

void OptionsDialog::updateWebEnabledStates()
{
    const bool webOn  = m_webEnabledCheck->isChecked();    // template web UI
    const bool restOn = m_webRestApiCheck->isChecked();    // JSON REST API
    const bool mcpOn  = m_webMcpCheck->isChecked();        // MCP endpoint
    const bool anyOn  = webOn || restOn || mcpOn;
    m_webMcpReadOnlyCheck->setEnabled(mcpOn);
    m_webPlaygroundCheck->setEnabled(restOn);

    // Shared server-level controls — relevant whenever either surface is served.
    m_webPortSpin->setEnabled(anyOn);
    m_webListenCombo->setEnabled(anyOn);
    m_webGzipCheck->setEnabled(anyOn);
    m_webUPnPCheck->setEnabled(anyOn);
    m_webHttpsCheck->setEnabled(anyOn);
    const bool httpsOn = anyOn && m_webHttpsCheck->isChecked();
    m_webCreateCertBtn->setEnabled(httpsOn && !m_webCertProcess);   // one key at a time
    m_webCertEdit->setEnabled(httpsOn);
    m_webCertBrowseBtn->setEnabled(httpsOn);
    m_webKeyEdit->setEnabled(httpsOn);
    m_webKeyBrowseBtn->setEnabled(httpsOn);

    // REST-only: the API key authenticates /api/v1/* (X-Api-Key).
    m_webApiKeyEdit->setEnabled(restOn || mcpOn);

    // Web-UI-only: template, session login and admin/guest accounts.
    m_webTemplateEdit->setEnabled(webOn);
    m_webTemplateBrowseBtn->setEnabled(webOn);
    m_webTemplateReloadBtn->setEnabled(webOn);
    m_webSessionTimeoutSpin->setEnabled(webOn);
    m_webAdminPasswordEdit->setEnabled(webOn);
    m_webAdminHiLevCheck->setEnabled(webOn);
    m_webGuestEnabledCheck->setEnabled(webOn);
    m_webGuestPasswordEdit->setEnabled(webOn && m_webGuestEnabledCheck->isChecked());
}

// ---------------------------------------------------------------------------
// Port test
// ---------------------------------------------------------------------------

void OptionsDialog::openPortTest(QPushButton* button)
{
    const int tcp = m_tcpPortSpin->value();
    const int udp = udpPortValue();

    // Legacy IPv4-only tester, kept in case it is wanted again: porttest.emule-project.net has no
    // AAAA record and dials back to the IPv4 address it observes, so behind CGNAT or any shared
    // egress its verdict is guaranteed to be "failed" regardless of how the ports are configured.
    //QDesktopServices::openUrl(QUrl(
    //    QStringLiteral("https://porttest.emule-project.net/connectiontest.php?tcpport=%1&udpport=%2")
    //        .arg(tcp).arg(udp)));

    // The page can only observe the family the browser happens to reach it over, so hand it our
    // own public addresses for the other one — otherwise a v6-preferring browser silently leaves
    // IPv4 untested, and vice versa. The daemon is the authority here: it may run on a different
    // host than this GUI, in which case our own addresses would be the wrong ones to test.
    const auto browser = [this, tcp, udp] { PortTest::open(m_ipc, this, tcp, udp); };
    // Always the ports the core listens on (#156, #340): nothing answers on edited, unsaved ones
    PortTest::NetworkTest::run(m_ipc, this, button, PortTest::Network::Ed2k, /*others*/ true, browser);
}

void OptionsDialog::openRouterPage()
{
    RouterPage::open(this);
}

// The value to store: the data of a list entry, else the typed text.
QString OptionsDialog::comboSelection(const QComboBox* combo)
{
    const int index = combo->currentIndex();
    const QString text = combo->currentText().trimmed();
    if (index >= 0 && text == combo->itemText(index))
        return combo->itemData(index).toString();
    return text;
}

void OptionsDialog::showComboSelection(QComboBox* combo, const QString& selection)
{
    const QSignalBlocker blocker(combo);
    const int index = combo->findData(selection, Qt::UserRole, Qt::MatchFixedString);
    if (index >= 0)
        combo->setCurrentIndex(index);
    else
        combo->setEditText(selection);   // address, subnet or an absent interface
    showTextStart(combo);
}

// A split-tunnel VPN adapter has no default route: pinned sockets reach only its
// subnets, so servers and peers fail with "network unreachable"
void OptionsDialog::updateBindHint()
{
    const QComboBox* combo = m_bindInterfaceCombo;
    const int index = combo->currentIndex();
    const bool noRoute = index > 0 && combo->currentText() == combo->itemText(index)
                         && combo->itemData(index, kNoRouteRole).toBool();
    if (noRoute) {
        m_bindHint->setText(tr("This interface has no default route (split-tunnel VPN?): servers "
                               "and peers outside its subnets are unreachable. Route all traffic "
                               "through it, or choose another interface."));
        m_bindHint->setStyleSheet(QStringLiteral("color: %1;").arg(roleColorName(TextRole::Error)));
    } else {
        m_bindHint->setText(tr("While the selected interface is not available, all P2P, Usenet and "
                               "update connections stay closed."));
        m_bindHint->setStyleSheet(QString());
    }
    m_bindHint->setEnabled(noRoute);
}

// a long entry would show its tail in the edit field, hiding the name
void OptionsDialog::showTextStart(QComboBox* combo)
{
    if (QLineEdit* edit = combo->lineEdit())
        edit->setCursorPosition(0);
}

void OptionsDialog::requestPortMapStatus()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::GetNetworkInfo);
    m_ipc->sendRequest(std::move(req), [self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (self && resp.isValid())
            self->showPortMapStatus(resp.fieldMap(1).value(QLatin1StringView("portmap")).toMap());
    });
}

void OptionsDialog::showPortMapStatus(const QCborMap& info)
{
    QString state = info.value(QLatin1StringView("statusText")).toString();
    if (state.isEmpty())
        return;
    const auto status = static_cast<PortMapStatus>(info.value(QLatin1StringView("status")).toInteger());
    if (status == PortMapStatus::Mapped || status == PortMapStatus::Degraded)
        state += QStringLiteral(" (%1)").arg(info.value(QLatin1StringView("methodText")).toString());
    m_portMapStatusLabel->setText(tr("Port forwarding: %1").arg(state));
    m_portMapStatusLabel->setToolTip(portMapStatusSummary(info).text);
}

void OptionsDialog::requestNetworkInterfaces()
{
    if (!m_ipc)
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::GetNetworkInterfaces);
    m_ipc->sendRequest(std::move(req), [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid())
            return;
        const QString bindSel = comboSelection(m_bindInterfaceCombo);
        const QString webSel = comboSelection(m_webListenCombo);
        // OS order follows bring-up order and changes per boot (#52): loopback
        // first, then natural sort by label (tun2 before tun10)
        // rawName: OS id an older config may still hold
        struct Entry { QString label; QString data; bool loopback = false; QString rawName{}; QString tip{}; bool noRoute = false; };
        std::vector<Entry> bindEntries;
        std::vector<Entry> webEntries;   // one per address, web server binds one
        const QCborArray list = resp.fieldArray(1);
        for (const QCborValue& v : list) {
            const QCborMap nif = v.toMap();
            const QString name = nif.value(QStringLiteral("name")).toString();
            const QString friendly = nif.value(QStringLiteral("friendlyName")).toString();
            const QString label = (friendly.isEmpty() || friendly == name)
                ? name : QStringLiteral("%1 (%2)").arg(friendly, name);
            QStringList addresses;
            QStringList shown;    // label: IPv4s and one routable IPv6, the rest in the tooltip
            bool hasV6 = false;
            bool loopback = false;
            for (const QCborValue& a : nif.value(QStringLiteral("addresses")).toArray()) {
                const QString address = a.toString();
                const QHostAddress host(address);
                addresses << address;
                loopback = loopback || host.isLoopback();
                if (host.protocol() == QAbstractSocket::IPv4Protocol) {
                    shown << address;
                } else if (!hasV6 && !host.isNull() && !host.isLinkLocal()) {
                    shown << address;
                    hasV6 = true;
                }
                // link-local v6 needs a scope to bind, skip it
                if (!host.isNull() && !(host.protocol() == QAbstractSocket::IPv6Protocol && host.isLinkLocal()))
                    webEntries.push_back({QStringLiteral("%1 — %2").arg(label, address), address,
                                          host.isLoopback()});
            }
            if (addresses.isEmpty())
                continue;
            // Windows id "iftype53_32774" changes when a VPN client recreates its adapter
            // on reconnect (#67); the adapter name ("Ethernet 2") stays, resolver takes both
            const QString stored = friendly.isEmpty() ? name : friendly;
            if (shown.isEmpty())
                shown << addresses.first();
            // absent = the core cannot tell (not Windows)
            const bool noRoute = nif.value(QStringLiteral("internetRoute")).isFalse();
            bindEntries.push_back({QStringLiteral("%1 — %2").arg(label, shown.join(QStringLiteral(", "))),
                                   stored, loopback, name, addresses.join(u'\n'), noRoute});
        }
        QCollator collator;
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);
        const auto fill = [&collator](QComboBox* combo, std::vector<Entry>& entries, const QString& selection) {
            std::ranges::sort(entries, [&collator](const Entry& a, const Entry& b) {
                if (a.loopback != b.loopback)
                    return a.loopback;
                return collator.compare(a.label, b.label) < 0;
            });
            const QSignalBlocker blocker(combo);
            combo->clear();
            combo->addItem(tr("Any"), QString());
            for (const Entry& e : entries) {
                combo->addItem(e.label, e.data);
                if (!e.rawName.isEmpty())
                    combo->setItemData(combo->count() - 1, e.rawName, kRawNameRole);
                if (!e.tip.isEmpty())
                    combo->setItemData(combo->count() - 1, e.tip, Qt::ToolTipRole);
                if (e.noRoute)
                    combo->setItemData(combo->count() - 1, true, kNoRouteRole);
            }
            showComboSelection(combo, selection);
        };
        fill(m_bindInterfaceCombo, bindEntries, bindSel);
        showBindSelection(bindSel);
        updateBindHint();
        fill(m_webListenCombo, webEntries, webSel);
    });
}

quint32 OptionsDialog::portMapProtocolMask() const
{
    quint32 mask = 0;
    if (m_portMapPcpCheck != nullptr && m_portMapPcpCheck->isChecked())
        mask |= 1u;
    if (m_portMapNatPmpCheck != nullptr && m_portMapNatPmpCheck->isChecked())
        mask |= 2u;
    if (m_portMapUPnPCheck != nullptr && m_portMapUPnPCheck->isChecked())
        mask |= 4u;
    return mask;
}

void OptionsDialog::requestGeoIpStatus()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        m_geoIpUpdateBtn->setEnabled(false);
        m_geoIpStatusLabel->setText(tr("Database: not connected to the core"));
        return;
    }
    m_geoIpUpdateBtn->setEnabled(true);
    Ipc::IpcMessage req(Ipc::IpcMsgType::GetGeoIpStatus);
    m_ipc->sendRequest(std::move(req),
                       [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid() || !resp.fieldBool(0))
            return;
        showGeoIpStatus(resp.field(1).toMap());
    });
}

void OptionsDialog::updateGeoIpNow()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // Store what's in the fields first, so "Update now" works before Apply
    const bool dbIp = geoIpSourceSelection() == 1;
    Ipc::IpcMessage creds(Ipc::IpcMsgType::SetPreferences);
    creds.append(QStringLiteral("geoIpSource"));
    creds.append(static_cast<qint64>(geoIpSourceSelection()));
    creds.append(QStringLiteral("geoIpAccountId"));
    creds.append(m_geoIpAccountEdit->text().trimmed());
    creds.append(QStringLiteral("geoIpLicenseKey"));
    creds.append(m_geoIpLicenseEdit->text().trimmed());
    m_ipc->sendRequest(std::move(creds));

    m_geoIpUpdateBtn->setEnabled(false);
    m_geoIpStatusLabel->setText(dbIp ? tr("Downloading the DB-IP country database...")
                                     : tr("Downloading the GeoLite2 country database..."));
    Ipc::IpcMessage req(Ipc::IpcMsgType::UpdateGeoIpDatabase);
    m_ipc->sendRequest(std::move(req),
                       [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        m_geoIpUpdateBtn->setEnabled(true);
        if (!resp.isValid() || !resp.fieldBool(0)) {
            m_geoIpStatusLabel->setText(tr("Update failed: the core did not answer"));
            return;
        }
        const QCborArray out = resp.field(1).toArray();
        const bool ok = out.at(0).toBool();
        const QString message = out.at(1).toString();
        showGeoIpStatus(out.at(2).toMap(), ok ? QString() : message);
        if (ok)
            CountryFlags::notifyChanged();
    });
}

void OptionsDialog::lookupNewsServerCountries()
{
    if (!m_ipc || !m_ipc->isConnected() || !m_usenetServerTable)
        return;

    QCborArray hosts;
    for (const QCborMap& server : std::as_const(m_newsServers)) {
        const QString host = server.value(QStringLiteral("host")).toString().trimmed();
        if (host.isEmpty() || m_newsServerCountries.contains(host)
            || m_newsServerLookups.contains(host))
            continue;
        m_newsServerLookups.insert(host);
        hosts.append(host);
    }
    if (hosts.isEmpty())
        return;

    Ipc::IpcMessage req(Ipc::IpcMsgType::LookupHostCountries);
    req.append(hosts);
    m_ipc->sendRequest(std::move(req),
                       [this, self = QPointer<OptionsDialog>(this), hosts](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        const QCborMap result = resp.isValid() && resp.fieldBool(0) ? resp.fieldMap(1) : QCborMap();
        for (const QCborValue& h : hosts) {
            const QString host = h.toString();
            m_newsServerLookups.remove(host);
            // A failed lookup still records "", so a dead host isn't re-asked per repaint
            m_newsServerCountries.insert(host, result.value(host).toString());
        }
        for (int i = 0; i < m_newsServers.size(); ++i)
            updateNewsServerRow(i);
    });
}

void OptionsDialog::showGeoIpStatus(const QCborMap& status, const QString& message)
{
    QString text;
    if (status.value(QStringLiteral("loaded")).toBool()) {
        const QDateTime built = QDateTime::fromSecsSinceEpoch(
            status.value(QStringLiteral("buildDate")).toInteger());
        const QString type = status.value(QStringLiteral("type")).toString();
        const QString name = type.startsWith(u"DBIP", Qt::CaseInsensitive)
                                 ? QStringLiteral("DB-IP Country Lite")
                                 : QStringLiteral("GeoLite2-Country");
        text = tr("Database: %1 from %2")
                   .arg(name, toDisplayString(built.date()));
    } else if (geoIpSourceSelection() == 1) {
        text = tr("Database: none — click \"Update now\" to download it");
    } else {
        text = tr("Database: none — enter your MaxMind account ID and license key");
    }
    if (status.value(QStringLiteral("updating")).toBool())
        text += tr(" (update running)");
    if (!message.isEmpty())
        text += QStringLiteral("\n") + tr("Last update failed: %1").arg(message);
    m_geoIpStatusLabel->setText(text);
}

// The word list behind "Auto cleanup file names of new downloads" (MFC FilenameCleanups).
// Edited as one entry per line; stored '|'-separated like stock.
void OptionsDialog::editFilenameCleanups()
{
    FitDialog dlg(this);
    dlg.setWindowTitle(tr("Filename Cleanup"));
    auto* layout = new QVBoxLayout(&dlg);
    layout->addWidget(new QLabel(
        tr("Text to remove from the names of new downloads. Case is ignored."), &dlg));

    auto* list = new QListWidget(&dlg);
    auto addWord = [list](const QString& word) {
        auto* item = new QListWidgetItem(word, list);
        item->setFlags(item->flags() | Qt::ItemIsEditable);
        return item;
    };
    auto fill = [&](const QString& words) {
        list->clear();
        for (const QString& word : words.split(u'|', Qt::SkipEmptyParts))
            addWord(word);
    };
    fill(m_filenameCleanups);
    layout->addWidget(list);

    auto* btnLayout = new QHBoxLayout;
    auto* addBtn = new QPushButton(tr("Add"), &dlg);
    connect(addBtn, &QPushButton::clicked, &dlg, [list, addWord]() {
        auto* item = addWord(QString());
        list->setCurrentItem(item);
        list->editItem(item);
    });
    auto* removeBtn = new QPushButton(tr("Remove"), &dlg);
    connect(removeBtn, &QPushButton::clicked, &dlg, [list]() { delete list->currentItem(); });
    auto* resetBtn = new QPushButton(tr("Reset to Default"), &dlg);
    connect(resetBtn, &QPushButton::clicked, &dlg,
            [fill]() { fill(QString::fromUtf16(kDefaultFilenameCleanups)); });
    btnLayout->addWidget(addBtn);
    btnLayout->addWidget(removeBtn);
    btnLayout->addStretch();
    btnLayout->addWidget(resetBtn);
    layout->addLayout(btnLayout);

    auto* btnBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(btnBox, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(btnBox, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(btnBox);

    DialogSizing::applySize(&dlg, QSize(360, 380), {}, DialogSizing::Fit::Layout);
    if (dlg.exec() != QDialog::Accepted)
        return;

    QString words;
    for (int i = 0; i < list->count(); ++i) {
        // '|' is the separator, so it cannot be part of an entry.
        const QString word = list->item(i)->text().remove(u'|').trimmed();
        if (!word.isEmpty())
            words += word + u'|';
    }
    if (words != m_filenameCleanups) {
        m_filenameCleanups = words;
        markDirty();
    }
}

void OptionsDialog::rehashAllSharedFiles()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    const auto answer = QMessageBox::question(
        this, tr("Rehash All Files"),
        tr("This reads every shared file from disk again and rebuilds known.met. "
           "It takes a long time and should only be used after hard disk errors.\n\n"
           "Sharing goes on with the current known.met until the rehash is done.\n\n"
           "Rehash all shared files now?"),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;

    m_rehashAllBtn->setEnabled(false);
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::RehashAllSharedFiles),
        [this, self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
            if (!self)
                return;
            m_rehashAllBtn->setEnabled(true);
            if (!resp.isValid() || resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0)) {
                AsyncMessageBox::warning(self, tr("Rehash All Files"),
                                     tr("The core did not start the rehash."));
                return;
            }
            const int queued = static_cast<int>(resp.field(1).toInteger());
            if (queued < 0) {
                AsyncMessageBox::information(self, tr("Rehash All Files"),
                                         tr("A rehash of all files is already running."));
            } else if (queued == 0) {
                AsyncMessageBox::information(self, tr("Rehash All Files"),
                                         tr("There are no shared files to rehash."));
            } else {
                AsyncMessageBox::information(self, tr("Rehash All Files"),
                    tr("Rehashing %n shared file(s) in the background. known.met is replaced "
                       "when all are done; the log shows the result.", nullptr, queued));
            }
        });
}

void OptionsDialog::updateSlotRateLabel()
{
    const bool on = m_slotRateCheck->isChecked();
    const int rate = on ? static_cast<int>(slotRateValue()) : m_slotRateSlider->value();
    m_slotRateLabel->setText(on ? limitText(rate) : tr("Automatic"));

    // Same division as UploadQueue::slotLadderAllows, two slots at least.
    // No estimate without an upload limit: the count then follows the measured rate.
    if (on && m_uploadLimitCheck->isChecked()) {
        m_slotCountLabel->setText(
            tr("about %1 slots").arg(std::max(m_uploadLimitSlider->value() / rate, 2)));
    } else {
        m_slotCountLabel->clear();
    }
}

bool OptionsDialog::hasPage(int page) const
{
    // The stack, not PageCount: a stored or --options index may name a page this
    // build leaves out
#ifndef EMULE_HAVE_BITTORRENT
    if (page == PageBitTorrent || page == PageBtConnection || page == PageBtI2p
        || page == PageBtSecurity)
        return false;   // empty slots
#endif
    // ToDo: credits page hidden until it is decided how credits are used
    if (page == PageEd3kCredits)
        return false;
    // ToDo: selling page hidden until it is decided if/how selling is used
    if (page == PageEd3kSelling)
        return false;
    if (page == PageFeeds)   // a tab of PageIndexers now
        return false;
#ifndef EMULE_HAVE_HOSTER_UPLOAD
    if (page == PageEd3kHosterUpload)
        return false;   // empty slot
#endif
    return page >= 0 && page < m_pages->count();
}

void OptionsDialog::validateDirectories(std::function<void()> onValid)
{
    // MFC CPPgDirectories::OnApply: the fields are typed in, so check them here
    // by value: the disk check below runs them later
    const auto focus = [this](QLineEdit* edit) {
        selectPage(PageDirectories);
        edit->setFocus();
        edit->selectAll();
    };
    const auto fail = [this, focus](QLineEdit* edit, const QString& text) {
        focus(edit);
        QMessageBox::warning(this, tr("Directories"), text);
    };
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    constexpr auto pathCase = Qt::CaseInsensitive;
#else
    constexpr auto pathCase = Qt::CaseSensitive;
#endif
    const bool local = !m_ipc || m_ipc->isLocalConnection();
    // Shell habit: "~/..." means the home folder, only known for a local core
    const auto expand = [local](QString path) {
        path = path.trimmed();
        if (local && (path == u'~' || path.startsWith(QLatin1StringView("~/"))))
            path = QDir::homePath() + path.mid(1);
        return path;
    };

    // Whole sentences per field, so translations need not splice words in
    struct Field {
        QLineEdit* edit;
        QString empty, relative, missing;
    };
    const Field incoming{m_incomingDirEdit, tr("Please enter the incoming folder."),
                         tr("The incoming folder must be a full path:\n%1"),
                         tr("The incoming folder does not exist:\n%1\n\nCreate it?")};
    const Field temp{m_tempDirEdits.value(0), tr("Please enter the temporary folder."),
                     tr("The temporary folder must be a full path:\n%1"),
                     tr("The temporary folder does not exist:\n%1\n\nCreate it?")};

    const QString incomingDir = expand(m_incomingDirEdit->text());
    if (incomingDir != m_incomingDirEdit->text())
        m_incomingDirEdit->setText(incomingDir);
    if (incomingDir.isEmpty())
        return fail(incoming.edit, incoming.empty);
    if (!QDir::isAbsolutePath(incomingDir))
        return fail(incoming.edit, incoming.relative.arg(incomingDir));

    // each folder with its own row: a message focuses that one
    QStringList tempDirs;
    QList<QLineEdit*> tempEdits;
    for (QLineEdit* edit : std::as_const(m_tempDirEdits)) {
        const QString dir = expand(edit->text());
        if (dir != edit->text())
            edit->setText(dir);
        if (dir.isEmpty() || tempDirs.contains(dir, pathCase))
            continue;
        tempDirs.append(dir);
        tempEdits.append(edit);
    }
    if (tempDirs.isEmpty())
        return fail(temp.edit, temp.empty);
    for (qsizetype i = 0; i < tempDirs.size(); ++i) {
        const QString& dir = tempDirs.at(i);
        if (!QDir::isAbsolutePath(dir))
            return fail(tempEdits.at(i), temp.relative.arg(dir));
        if (QDir::cleanPath(incomingDir).compare(QDir::cleanPath(dir), pathCase) == 0)
            return fail(tempEdits.at(i), tr("The temporary folder can't be the same as the incoming folder."));
    }

    // A remote core has its own disk: it creates missing folders itself
    if (!local) {
        onValid();
        return;
    }
    // Looked at on a worker: a sleeping disk must not freeze the dialog
    QList<std::pair<QLineEdit*, QString>> checks{{incoming.edit, incomingDir}};
    QStringList paths{incomingDir};
    for (qsizetype i = 0; i < tempDirs.size(); ++i) {
        checks.append({tempEdits.at(i), tempDirs.at(i)});
        paths.append(tempDirs.at(i));
    }
    const auto missingText = [incoming, temp](const QLineEdit* edit) {
        return edit == incoming.edit ? incoming.missing : temp.missing;
    };
    setChecking(true);
    FolderLister::pathStates(nullptr, paths, this,
        [this, checks, missingText, fail, focus, onValid = std::move(onValid)](
            bool, const QList<PathState>& states) {
            setChecking(false);
            if (states.size() != checks.size()) {
                m_applyBtn->setEnabled(true);
                return;
            }
            // MFC asks per folder, in field order
            QStringList create;
            for (qsizetype i = 0; i < checks.size(); ++i) {
                const auto& [edit, path] = checks.at(i);
                if (states.at(i) == PathState::File) {
                    m_applyBtn->setEnabled(true);
                    fail(edit, tr("This is a file, not a folder:\n%1").arg(path));
                    return;
                }
                if (states.at(i) == PathState::Folder || create.contains(path))
                    continue;
                // Drive unplugged: no prompt, mkpath would make /Volumes/X on the boot disk.
                // Core skips offline temp dirs itself.
                if (volumeMissing(path)) {
                    logDebug(QStringLiteral("Options: folder on an offline drive kept: %1").arg(path));
                    continue;
                }
                if (QMessageBox::question(this, tr("Directories"), missingText(edit).arg(path))
                    != QMessageBox::Yes) {
                    m_applyBtn->setEnabled(true);
                    focus(edit);
                    return;
                }
                create.append(path);
            }
            if (create.isEmpty()) {
                onValid();
                return;
            }
            setChecking(true);
            FolderLister::makeLocalFolders(create, this,
                [this, checks, fail, onValid](const QString& failed) {
                    setChecking(false);
                    if (failed.isEmpty()) {
                        onValid();
                        return;
                    }
                    m_applyBtn->setEnabled(true);
                    const auto it = std::ranges::find_if(checks, [&failed](const auto& c) { return c.second == failed; });
                    fail(it != checks.end() ? it->first : m_incomingDirEdit,
                         tr("Could not create the folder:\n%1").arg(failed));
                });
        });
}

void OptionsDialog::setChecking(bool on)
{
    m_checking = on;
    m_okBtn->setEnabled(!on);
    if (on)
        m_applyBtn->setEnabled(false);
}

void OptionsDialog::checkNewSharedDirs(std::function<void()> onValid)
{
    const SharedDirsEdit edit = m_folderTreeModel->sharedDirsEdit();
    const SharedDirState::DirIndex before(edit.base.value_or(QStringList{}));
    QStringList added = edit.dirs;
    added.removeIf([&before](const QString& d) { return before.contains(d); });
    if (added.isEmpty()) {
        onValid();
        return;
    }
    setChecking(true);
    ShareCheck::confirm(m_ipc, this, added, [this, onValid = std::move(onValid)](bool go) {
        setChecking(false);
        m_applyBtn->setEnabled(true);
        if (!isVisible())
            return;   // cancelled meanwhile
        if (go)
            onValid();
        else
            selectPage(PageDirectories);
    });
}

QLabel* OptionsDialog::addFolderStatus(QLineEdit* edit)
{
    auto* label = new QLabel(edit->parentWidget());
    label->setObjectName(QStringLiteral("folderStatus"));
    m_folderStatus.insert(edit, label);
    connect(edit, &QLineEdit::textChanged, label, [this, label] {
        label->clear();
        if (m_folderStatusTimer)
            m_folderStatusTimer->start(500);
    });
    return label;
}

void OptionsDialog::updateFolderStatus()
{
    constexpr int kAgainMs = 30'000;
    if (!isVisible() || m_pages->currentIndex() != PageDirectories)
        return;   // onPageChanged() starts it again
    const quint64 check = ++m_folderStatusCheck;
    m_folderStatusTimer->start(kAgainMs);

    QStringList paths;
    QList<QPointer<QLabel>> labels;
    for (const QLineEdit* edit : QList<const QLineEdit*>{m_incomingDirEdit} + QList<const QLineEdit*>(m_tempDirEdits.cbegin(), m_tempDirEdits.cend())) {
        const QString path = edit->text().trimmed();
        if (path.isEmpty() || path.startsWith(u'~'))
            continue;   // "~" is resolved on Apply
        paths << path;
        labels << m_folderStatus.value(edit);
    }
    FolderLister::folderStatus(m_ipc, paths, this, [this, check, labels](bool ok, const QList<FolderStatus>& states) {
        if (!ok || check != m_folderStatusCheck)
            return;
        constexpr qint64 kLowSpace = 1LL << 30;
        const qint64 low = std::max<qint64>(kLowSpace, thePrefs.checkDiskspace() ? qint64(thePrefs.minFreeDiskSpace()) : 0);
        for (qsizetype i = 0; i < labels.size(); ++i) {
            if (!labels.at(i))
                continue;
            const FolderStatus& s = states.at(i);
            TextRole role = TextRole::Error;
            QString text;
            if (s.state == PathState::Offline)
                text = tr("The drive is not available");
            else if (s.state == PathState::Missing)
                text = tr("The folder does not exist");
            else if (s.state == PathState::File)
                text = tr("This is a file, not a folder");
            else if (!s.readable)
                text = tr("No permission to open the folder");
            else if (!s.writable)
                text = tr("No permission to write to the folder");
            else if (!s.free)
                text = tr("Available");
            else if (*s.free < low) {
                role = TextRole::Caution;
                text = tr("Low disk space: %1 free").arg(formatByteSize(*s.free));
            } else
                text = tr("Available, %1 free").arg(formatByteSize(*s.free));
            const bool fine = s.state == PathState::Folder && s.readable && s.writable && role == TextRole::Error;
            labels.at(i)->setStyleSheet(QStringLiteral("color: %1;").arg(fine ? QStringLiteral("gray") : roleColorName(role)));
            labels.at(i)->setText(text);
        }
    });

    if (!m_ipc || !m_ipc->isConnected()) {
        QStringList dirs;
        for (const DownloadCategory& cat : thePrefs.categories())
            dirs << cat.incomingPath;
        updateSharedFolderStatus(check, dirs);
        return;
    }
    // the categories live in the core only
    const QPointer<OptionsDialog> self(this);
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetCategories), [self, check](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        QStringList dirs;
        if (resp.isValid() && resp.fieldBool(0))
            for (const QCborValue& v : resp.fieldArray(1))
                dirs << v.toMap().value(QStringLiteral("incoming")).toString();
        self->updateSharedFolderStatus(check, dirs);
    });
}

void OptionsDialog::updateSharedFolderStatus(quint64 check, const QStringList& categoryDirs)
{
    if (check != m_folderStatusCheck)
        return;
    QStringList others = sharedDirsChecked() + categoryDirs;
    others.removeAll(QString());
    others.removeDuplicates();
    if (others.isEmpty()) {
        showSharedFolderStatus({}, false);
        return;
    }
    FolderLister::pathStates(m_ipc, others, this, [this, check, others](bool ok, const QList<PathState>& states) {
        if (!ok || check != m_folderStatusCheck)
            return;
        QStringList gone;
        bool offline = false;
        for (qsizetype i = 0; i < others.size(); ++i) {
            if (states.at(i) == PathState::Folder)
                continue;
            gone << QDir::toNativeSeparators(others.at(i));
            offline = offline || states.at(i) == PathState::Offline;
        }
        showSharedFolderStatus(gone, offline);
    });
}

void OptionsDialog::showSharedFolderStatus(const QStringList& gone, bool offline)
{
    constexpr int kListed = 3;
    constexpr int kInTip = 30;
    m_sharedDirsStatus->setVisible(!gone.isEmpty());
    if (gone.isEmpty())
        return;
    QString text = tr("%n shared or category folder(s) not available:", nullptr, int(gone.size()))
        + u' ' + gone.mid(0, kListed).join(QStringLiteral(", "));
    if (gone.size() > kListed)
        text += QStringLiteral(", ...");
    if (offline)
        text += u'\n' + tr("A drive or network share is offline.");
    m_sharedDirsStatus->setTextFormat(Qt::PlainText);
    m_sharedDirsStatus->setText(text);
    m_sharedDirsStatus->setToolTip(gone.mid(0, kInTip).join(u'\n'));
}

// UDP port 0 = off: set only in the config file, no GUI switch. Kept on save.
void OptionsDialog::setUdpOff(bool off)
{
    m_udpOff = off;
    m_udpPortSpin->setEnabled(!off);
    m_udpPortSpin->setToolTip(off ? tr("UDP is disabled in the config file (udpPort: 0)") : QString());
    // Kad needs UDP (MFC PPgConnection greys it out too)
    m_kadEnabledCheck->setEnabled(!off);
    m_kadEnabledCheck->setToolTip(off ? tr("Kad needs UDP, which is disabled in the config file")
                                      : QString());
}

int OptionsDialog::udpPortValue() const
{
    if (m_portsJoined)
        return m_tcpPortSpin->value();
    return m_udpOff ? 0 : m_udpPortSpin->value();
}

void OptionsDialog::setPortsJoined(bool joined)
{
    m_portsJoined = m_portsJoined || joined;   // joined stays joined
    m_udpPortLabel->setVisible(!m_portsJoined);
    m_udpPortSpin->setVisible(!m_portsJoined);
    m_tcpPortLabel->setText(m_portsJoined ? tr("TCP/UDP") : tr("TCP"));
    m_tcpPortSpin->setToolTip(m_portsJoined ? tr("One port for eD2K TCP and UDP, Kad and ed3k") : QString());
}


#ifdef EMULE_HAVE_BITTORRENT
void OptionsDialog::updateBtGlobalLimits()
{
    constexpr int kNoCap = 1000000;
    const bool limited = m_limitBtCheck->isChecked();
    const int down = limited && m_downloadLimitCheck->isChecked() ? m_downloadLimitSlider->value() : 0;
    const int up = limited && m_uploadLimitCheck->isChecked() ? m_uploadLimitSlider->value() : 0;
    // A cap above the global limit would never bite
    m_btMaxDownSpin->setMaximum(down > 0 ? down : kNoCap);
    m_btMaxUpSpin->setMaximum(up > 0 ? up : kNoCap);
    const auto text = [](int kbps) { return kbps > 0 ? limitText(kbps) : tr("unlimited"); };
    m_btGlobalLimitsLabel->setText(
        tr("Download: %1, upload: %2").arg(text(down), text(up)));
}

bool OptionsDialog::validateBtPort()
{
    // Off, the port stays closed
    if (!m_btEnabledCheck->isChecked())
        return true;
    const int bt = m_btPortSpin->value();
    const std::pair<int, QString> others[] = {
        {m_tcpPortSpin->value(), tr("The BitTorrent port is the eD2K TCP port.")},
        {udpPortValue(), tr("The BitTorrent port is the eD2K UDP port.")},
        // Greyed while neither web UI, REST nor MCP listens
        {m_webPortSpin->isEnabled() ? m_webPortSpin->value() : 0,
         tr("The BitTorrent port is the web server port.")},
        {m_corePortSpin->value(), tr("The BitTorrent port is the core port.")},
    };
    for (const auto& [port, text] : others) {
        if (port != bt)
            continue;
        selectPage(PageBtConnection);
        m_btPortSpin->setFocus();
        m_btPortSpin->selectAll();
        QMessageBox::warning(this, tr("BitTorrent"),
                             text + QLatin1Char('\n') + tr("Please choose another port."));
        return false;
    }
    return true;
}
#endif

void OptionsDialog::showBindSelection(const QString& selection)
{
    QComboBox* combo = m_bindInterfaceCombo;
    if (selection.isEmpty() || combo->findData(selection, Qt::UserRole, Qt::MatchFixedString) >= 0)
        return;
    const QSignalBlocker blocker(combo);
    // saved as the OS id by an older version: select the entry, Apply stores the name
    if (const int index = combo->findData(selection, kRawNameRole, Qt::MatchFixedString); index >= 0) {
        combo->setCurrentIndex(index);
        showTextStart(combo);
        return;
    }
    // address or subnet: free text, nothing to list
    if (!QHostAddress(selection).isNull() || selection.contains(u'/'))
        return;
    // an interface that is gone blocks all traffic: show it, not a bare id
    combo->addItem(tr("%1 — not available").arg(selection), selection);
    combo->setCurrentIndex(combo->count() - 1);
    showTextStart(combo);
}

void OptionsDialog::updateGeoIpSourceUi()
{
    const bool maxMind = geoIpSourceSelection() == 0;
    for (QWidget* w : {static_cast<QWidget*>(m_geoIpAccountLabel), static_cast<QWidget*>(m_geoIpAccountEdit),
                       static_cast<QWidget*>(m_geoIpLicenseLabel), static_cast<QWidget*>(m_geoIpLicenseEdit)})
        w->setEnabled(maxMind);
    // DB-IP Lite is CC BY 4.0: the link back is required
    m_geoIpInfoLabel->setText(
        maxMind ? tr("A database ships with each release. An optional free "
                     "<a href=\"https://www.maxmind.com/en/geolite2/signup\">MaxMind GeoLite2</a> "
                     "account keeps it current in between. This product includes GeoLite2 data "
                     "created by MaxMind.")
                : tr("DB-IP Country Lite is free and needs no account; it is updated monthly. "
                     "<a href=\"https://db-ip.com\">IP Geolocation by DB-IP</a> "
                     "(CC BY 4.0)."));
}

int OptionsDialog::geoIpSourceSelection() const
{
    return m_geoIpSourceCombo ? m_geoIpSourceCombo->currentData().toInt() : 0;
}

void OptionsDialog::fillProxyDohCombo(const QString& current, const QStringList& custom)
{
    m_proxyDohCombo->clear();
    m_proxyDohCombo->addItem(tr("Off"));
    m_proxyDohCombo->setItemData(0, tr("No lookups behind a proxy: no flags for names"), Qt::ToolTipRole);
    for (const DohProvider& p : dohProviders()) {
        m_proxyDohCombo->addItem(p.url);
        m_proxyDohCombo->setItemData(m_proxyDohCombo->count() - 1, p.name, Qt::ToolTipRole);
    }
    QStringList all = custom;
    if (const QString cur = current.trimmed(); !cur.isEmpty() && !all.contains(cur))
        all << cur;
    for (const QString& url : std::as_const(all)) {
        if (m_proxyDohCombo->findText(url) >= 0)
            continue;
        m_proxyDohCombo->addItem(url);
        m_proxyDohCombo->setItemData(m_proxyDohCombo->count() - 1, true, Qt::UserRole + 1);   // user-added
    }
    const int i = current.trimmed().isEmpty() ? 0 : m_proxyDohCombo->findText(current.trimmed());
    m_proxyDohCombo->setCurrentIndex(std::max(i, 0));
    updateProxyDohRemoveButton();
}

QString OptionsDialog::proxyDohUrlFromCombo() const
{
    const QString text = m_proxyDohCombo->currentText().trimmed();
    return text.isEmpty() || text == m_proxyDohCombo->itemText(0) ? QString() : text;
}

QStringList OptionsDialog::proxyDohCustomUrls() const
{
    QStringList out;
    for (int i = 1; i < m_proxyDohCombo->count(); ++i)
        if (m_proxyDohCombo->itemData(i, Qt::UserRole + 1).toBool())
            out << m_proxyDohCombo->itemText(i);
    if (const QString typed = proxyDohUrlFromCombo(); isValidDohUrl(typed) && m_proxyDohCombo->findText(typed) < 0)
        out << typed;
    return Preferences::cleanDohUrls(out);
}

void OptionsDialog::updateProxyDohRemoveButton()
{
    const int i = m_proxyDohCombo->findText(m_proxyDohCombo->currentText().trimmed());
    m_proxyDohRemoveBtn->setEnabled(m_proxyDohCombo->isEnabled() && i > 0
                                    && m_proxyDohCombo->itemData(i, Qt::UserRole + 1).toBool());
}

QStringList OptionsDialog::archivePasswordLines() const
{
    // not trimmed: a space can be part of a password
    QStringList out;
    for (QString line : m_archivePasswordsEdit->toPlainText().split(QLatin1Char('\n'))) {
        line.remove(QLatin1Char('\r'));
        if (!line.isEmpty() && !out.contains(line))
            out.append(line);
    }
    return out;
}

QStringList OptionsDialog::skippedShareExtensionList() const
{
    static const QRegularExpression kSep(QStringLiteral("[\\s,;]+"));
    return Preferences::normalizedExtensions(m_skippedShareExtsEdit->text().split(kSep, Qt::SkipEmptyParts));
}

void OptionsDialog::openPreferencesFile()
{
    // Without a core the GUI's own copy is the file
    const bool core = m_ipc && m_ipc->isConnected();
    const QString local = core ? QString() : thePrefs.filePath();
    if (!core && (local.isEmpty() || !QFileInfo::exists(local))) {
        QMessageBox::warning(this, tr("Preferences File"),
                             tr("The preferences file was not found:\n%1").arg(QDir::toNativeSeparators(local)));
        return;
    }
    // own editor, not the OS file association; the core's file over IPC, also a remote one
    TextFileEditDialog::editConfig(m_ipc, Ipc::ConfigFileName::Preferences, local, tr("Preferences File"), this,
        [self = QPointer<OptionsDialog>(this)](const QString&) {
            if (self && self->m_ipc && self->m_ipc->isConnected())
                self->reloadPreferencesFile();
        });
}

void OptionsDialog::reloadPreferencesFile()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::information(this, tr("Preferences File"), tr("Not connected to a core."));
        return;
    }
    // Unsaved edits here would be replaced by the file's values
    if (m_applyBtn->isEnabled()
        && QMessageBox::question(this, tr("Preferences File"),
                                 tr("Changes in this dialog that are not applied yet will be lost. Reload anyway?"))
               != QMessageBox::Yes)
        return;

    m_reloadPrefsFileBtn->setEnabled(false);
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::ReloadPreferences),
                       [self = QPointer<OptionsDialog>(this), ipc = QPointer<IpcClient>(m_ipc)](
                           const Ipc::IpcMessage& reload) {
        if (!self)
            return;
        self->m_reloadPrefsFileBtn->setEnabled(true);
        if (!reload.isValid())
            return;   // connection dropped
        if (reload.type() == Ipc::IpcMsgType::Error || !reload.fieldBool(0)) {
            AsyncMessageBox::warning(self, tr("Preferences File"),
                                 tr("Reload failed: %1").arg(reload.fieldString(1)));
            return;
        }
        showPrefSaveResult(self, reload);
        const QCborArray changed = reload.fieldMap(1).value(QStringLiteral("changed")).toArray();
        showPortChangeResult(self, reload, [ipc] {
            if (ipc)
                ipc->sendRestart();
        });
        if (changed.isEmpty()) {
            AsyncMessageBox::information(self, tr("Preferences File"),
                                     tr("Preferences reloaded. No setting changed."));
            return;
        }
        QStringList keys;
        for (const QCborValue& k : changed)
            keys.append(k.toString());
        ScrollMessageBox::open(QMessageBox::Information, self, tr("Preferences File"),
                                 tr("Preferences reloaded. %n setting(s) changed:\n%1", nullptr, int(keys.size()))
                                     .arg(keys.join(QStringLiteral(", "))));

        // The pages show the new values; the GUI copy follows the core's
        if (!ipc)
            return;
        ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetPreferences),
                         [self, ipc](const Ipc::IpcMessage& prefs) {
            if (!prefs.isValid() || !prefs.fieldBool(0))
                return;
            thePrefs.updateFromCbor(prefs.fieldMap(1));
            if (ipc)
                emit ipc->preferencesMirrored();
            if (!self)
                return;
            self->showCoreValues(prefs.fieldMap(1));
        });
    });
}

void OptionsDialog::linkLimitSliders(bool downMoved)
{
    if (m_loading || m_linkingLimits || !m_uploadLimitCheck->isChecked()
        || !m_downloadLimitCheck->isChecked())
        return;
    const SpeedRules::Limits held = SpeedRules::linkLimits(
        {static_cast<uint32>(m_uploadLimitSlider->value()),
         static_cast<uint32>(m_downloadLimitSlider->value())},
        downMoved, static_cast<uint32>(m_uploadLimitSlider->maximum()));
    m_linkingLimits = true;
    m_uploadLimitSlider->setValue(static_cast<int>(held.up));
    m_downloadLimitSlider->setValue(static_cast<int>(held.down));
    m_linkingLimits = false;
}

QStringList OptionsDialog::tempDirsFromEdit() const
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    constexpr auto pathCase = Qt::CaseInsensitive;
#else
    constexpr auto pathCase = Qt::CaseSensitive;
#endif
    QStringList dirs;
    for (const QLineEdit* edit : m_tempDirEdits) {
        const QString dir = edit->text().trimmed();
        if (!dir.isEmpty() && !dirs.contains(dir, pathCase))
            dirs.append(dir);
    }
    return dirs;
}

QStringList OptionsDialog::sharedDirsChecked() const
{
    return m_folderTreeModel->checkedPaths();
}

void OptionsDialog::setSharedDirsChecked(const QStringList& dirs)
{
    m_folderTreeModel->setCheckedPaths(dirs);
    for (const QString& root : uncShareRoots(dirs))
        m_folderTreeModel->addRoot(root, uncLabel(root));
}

QStringList OptionsDialog::unshareableDirs() const
{
    // the folders as edited here, not as last saved
    QStringList dirs = tempDirsFromEdit();
    dirs << m_incomingDirEdit->text().trimmed() << thePrefs.configDir();
    return dirs;
}

void OptionsDialog::showSharedDirsMenu(const QModelIndex& index, const QPoint& globalPos)
{
    // MFC CDirectoryTreeCtrl::OnContextMenu (DirectoryTreeCtrl.cpp:459), laid out like
    // the Shared Files tree's menu. Checks only: Apply shares them.
    const QString path = m_folderTreeModel->filePath(index);
    if (path.isEmpty())
        return;   // beside the rows, or a NAS node
    m_sharedDirsTree->setCurrentIndex(index);
    const QPersistentModelIndex row(index);
    const bool checked = m_folderTreeModel->isChecked(index);
    const bool shareable = !SharedDirState::isSharedDir(unshareableDirs(), path);
    const auto check = [this, row](bool on) {
        m_folderTreeModel->setData(row, on ? Qt::Checked : Qt::Unchecked, Qt::CheckStateRole);
    };

    QMenu menu(this);
    menu.addAction(skinIcon(QStringLiteral(":/icons/FolderOpen.ico")), tr("Open Folder"), this, [this, path] {
        openLocal(this, path);
    })->setEnabled(!FolderLister::remote(m_ipc));
    menu.addSeparator();
    menu.addAction(tr("Share Directory"), this, [check] { check(true); })->setEnabled(!checked && shareable);
    menu.addAction(tr("Share with Subdirectories"), this, [this, row, check, shareable] {
        if (shareable)
            check(true);   // at once, the folders below follow
        m_folderTreeModel->setSubtreeChecked(row, true, unshareableDirs());
    })->setEnabled(shareable || m_folderTreeModel->hasChildren(index));   // later subfolders count
    menu.addSeparator();
    menu.addAction(tr("Unshare Directory"), this, [check] { check(false); })->setEnabled(checked);
    menu.addAction(tr("Unshare with Subdirectories"), this, [this, row] {
        m_folderTreeModel->setSubtreeChecked(row, false);
    })->setEnabled(checked || m_folderTreeModel->hasCheckedBelow(index));
    if (m_folderTreeModel->isAddedRoot(index)) {
        // MFC MP_REMOVESHARE: an added UNC root goes with every share below it
        menu.addSeparator();
        menu.addAction(tr("Remove %1").arg(uncLabel(path)), this, [this, path] {
            m_folderTreeModel->removeRoot(path);
        });
    }
    menu.exec(globalPos);
}

void OptionsDialog::updateSingleTransferChecks()
{
    const QCheckBox* node = m_ed3kPages ? m_ed3kPages->nodeEnabledCheck() : nullptr;
    const bool ed3kOn = node && node->isChecked();
    Ed3kOptionsPages::gateSingleTransfer(m_usenetSingleCheck, ed3kOn, m_usenetEnabledCheck && m_usenetEnabledCheck->isChecked());
    Ed3kOptionsPages::gateSingleTransfer(m_btSingleCheck, ed3kOn, m_btEnabledCheck && m_btEnabledCheck->isChecked());
    // peers in Transfers: greyed while single transfer mode is in effect (always shown then)
    if (m_btPeersCheck && m_btSingleCheck) {
        const bool single = m_btSingleCheck->isEnabled() && m_btSingleCheck->isChecked();
        m_btPeersCheck->setEnabled(!single);
        m_btPeersCheck->setToolTip(single
            ? tr("Always on while single transfer mode for torrents is on.")
            : tr("Lists the BitTorrent peers of torrents joined with ed3k in the Transfers window's "
                 "Downloading and Uploading lists, next to their eD2K and ed3k clients."));
    }
}

QString OptionsDialog::coreToken() const
{
    QString token = m_ipc ? m_ipc->coreToken() : QString{};
    if (token.isEmpty() && !thePrefs.ipcTokens().isEmpty())
        token = thePrefs.ipcTokens().first();
    if (token.isEmpty() && !CoreAttachment::instance().isRemote() && !thePrefs.filePath().isEmpty()) {
        // First run: the core made the token after this GUI read preferences.yml
        Preferences fromFile;
        if (fromFile.peek(thePrefs.filePath()) && !fromFile.ipcTokens().isEmpty())
            token = fromFile.ipcTokens().first();
    }
    return token;
}

QString OptionsDialog::localToken() const
{
    if (!thePrefs.ipcTokens().isEmpty())
        return thePrefs.ipcTokens().first();
    // own prefs without one (Docker GUI): what the local core told us
    return m_ipc && !CoreAttachment::instance().isRemote() ? m_ipc->coreToken() : QString{};
}

void OptionsDialog::pairPhone()
{
    PhonePairDialog::request(m_ipc, coreToken(), this);
}

void OptionsDialog::createConnectScript()
{
    const auto& attach = CoreAttachment::instance();
    const bool local = !attach.isRemote();
    const uint16_t port = attach.port() != 0 ? attach.port() : thePrefs.ipcPort();
    CoreScriptDialog dlg(local, attach.host(), port, coreToken(), thePrefs.ipcListenAddress(), m_ipc, this);
    dlg.exec();
    // The core moved already: keep Apply from moving it back
    if (const QString listen = dlg.changedListenAddress(); !listen.isEmpty()) {
        const bool fieldWasPref = m_coreAddressEdit->text().trimmed() == thePrefs.ipcListenAddress();
        thePrefs.setIpcListenAddress(listen);
        if (fieldWasPref)
            m_coreAddressEdit->setText(listen);
    }
}

void OptionsDialog::loadTunnelPeers()
{
    m_tunnelPeersTree->clear();
    m_tunnelPeersRemoved.clear();
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetTunnelPeers),
                       [self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid() || !resp.fieldBool(0))
            return;
        self->m_tunnelPeersTree->clear();
        for (const QCborValue& v : resp.fieldArray(1)) {
            const QCborMap row = v.toMap();
            const QString node = row.value(QStringLiteral("nodeId")).toString();
            if (self->m_tunnelPeersRemoved.contains(node))
                continue;
            auto* item = new QTreeWidgetItem(self->m_tunnelPeersTree);
            item->setText(0, row.value(QStringLiteral("name")).toString());
            item->setText(1, node.toUpper());
            item->setData(1, Qt::UserRole, node);
        }
    });
}

void OptionsDialog::refreshDateFormatSamples()
{
    if (!m_dateFormatCombo)
        return;
    const QDateTime now = QDateTime::currentDateTime();
    const QString lang = m_langCombo ? m_langCombo->currentData().toString() : QString{};
    m_dateFormatCombo->setItemText(0, tr("Operating system locale (%1)")
        .arg(dateFormatSample(DateFormatMode::System, lang, now)));
    m_dateFormatCombo->setItemText(1, tr("Language setting (%1)")
        .arg(dateFormatSample(DateFormatMode::Language, lang, now)));
    m_dateFormatCombo->setItemText(2, tr("ISO 8601 (%1)")
        .arg(dateFormatSample(DateFormatMode::Iso, lang, now)));
}

void OptionsDialog::editBtDefaultTrackers()
{
    TrackerListDialog dlg({tr("Default Trackers"),
                           tr("Added to new public torrents (not private, not I2P), each in a tier of its "
                              "own after the torrent's trackers. One per line:"),
                           QStringLiteral("udp://tracker.example.org:6969/announce"),
                           QStringLiteral("DefaultTrackersDialog"), {}, {}},
                          menuIcon("Server.ico"), m_btDefaultTrackers, this);
    if (dlg.exec() != QDialog::Accepted)
        return;
    if (const QStringList list = dlg.trackers(); list != m_btDefaultTrackers) {
        m_btDefaultTrackers = list;
        updateBtDefaultTrackersLabel();
        markDirty();
    }
}

void OptionsDialog::updateBtDefaultTrackersLabel()
{
    if (m_btDefaultTrackersLabel)
        m_btDefaultTrackersLabel->setText(
            m_btDefaultTrackers.isEmpty()
                ? tr("Default trackers: none")
                : tr("Default trackers: %n", nullptr, int(m_btDefaultTrackers.size())));
}


void OptionsDialog::setTempDirRows(const QStringList& dirs)
{
    while (QLayoutItem* row = m_tempDirRows->takeAt(0)) {
        if (QLayout* l = row->layout()) {
            while (QLayoutItem* w = l->takeAt(0)) {
                delete w->widget();
                delete w;
            }
        }
        delete row;
    }
    for (const QLineEdit* edit : std::as_const(m_tempDirEdits))
        m_folderStatus.remove(edit);
    m_tempDirEdits.clear();
    for (const QString& dir : dirs)
        addTempDirRow(dir);
    if (m_tempDirEdits.isEmpty())
        addTempDirRow({});
}

QLineEdit* OptionsDialog::addTempDirRow(const QString& dir)
{
    auto* parent = m_tempDirRows->parentWidget();
    auto* row = new QGridLayout;
    auto* edit = new QLineEdit(dir, parent);
    row->addWidget(edit, 0, 0);
    auto* browse = new QPushButton(parent);
    browse->setIcon(style()->standardIcon(QStyle::SP_DirOpenIcon));
    browse->setFixedSize(28, 28);
    browse->setToolTip(tr("Select Temporary Directory"));
    row->addWidget(browse, 0, 1);
    auto* remove = new QPushButton(parent);
    remove->setIcon(style()->standardIcon(QStyle::SP_DialogCloseButton));
    remove->setFixedSize(28, 28);
    remove->setToolTip(tr("Remove this temporary folder"));
    remove->setObjectName(QStringLiteral("tempDirRemove"));
    row->addWidget(remove, 0, 2);
    row->addWidget(addFolderStatus(edit), 1, 0, 1, 3);
    m_tempDirRows->addLayout(row);
    m_tempDirEdits.append(edit);

    connect(edit, &QLineEdit::textChanged, this, &OptionsDialog::markDirty);
    connect(browse, &QPushButton::clicked, this, [this, edit] {
        const QString picked = FolderPickerDialog::getExistingDirectory(
            this, m_ipc, QStringLiteral("tempDir"), tr("Select Temporary Directory"), edit->text().trimmed());
        if (!picked.isEmpty())
            edit->setText(picked);
    });
    connect(remove, &QPushButton::clicked, this, [this, row, edit] {
        if (m_tempDirEdits.size() < 2)
            return;
        m_tempDirEdits.removeOne(edit);
        m_folderStatus.remove(edit);
        m_tempDirRows->removeItem(row);
        while (QLayoutItem* w = row->takeAt(0)) {
            if (QWidget* widget = w->widget())
                widget->deleteLater();   // its own click is still running
            delete w;
        }
        delete row;
        updateTempDirRemoveButtons();
        markDirty();
    });
    updateTempDirRemoveButtons();
    return edit;
}

void OptionsDialog::updateTempDirRemoveButtons()
{
    const bool several = m_tempDirEdits.size() > 1;
    for (int i = 0; i < m_tempDirRows->count(); ++i)
        if (QLayout* l = m_tempDirRows->itemAt(i)->layout())
            for (int j = 0; j < l->count(); ++j)
                if (QWidget* w = l->itemAt(j)->widget(); w && w->objectName() == u"tempDirRemove")
                    w->setVisible(several);
}

quint32 OptionsDialog::slotRateValue() const
{
    if (!m_slotRateCheck->isChecked())
        return 0;
    const auto rate = static_cast<quint32>(m_slotRateSlider->value());
    return m_slotRateAboveGui > rate && m_slotRateSlider->value() == m_slotRateSlider->maximum()
        ? m_slotRateAboveGui : rate;
}

void OptionsDialog::updateSlotRateRange()
{
    const int lineKB = m_uploadLimitCheck->isChecked() ? m_uploadLimitSlider->value()
                                                       : m_capacityUploadSpin->value();
    const auto max = static_cast<int>(lineKB >= static_cast<int>(Preferences::kFastUploadLineKB)
                                          ? Preferences::kMaxUploadSlotTargetRateGuiFast
                                          : Preferences::kMaxUploadSlotTargetRateGui);
    const int oldMax = m_slotRateSlider->maximum();
    if (max == oldMax)
        return;
    // a YAML rate parked at the old max moves up with it; lowering clamps by itself
    const bool parked = m_slotRateSlider->value() == oldMax
        && m_slotRateAboveGui > static_cast<quint32>(oldMax);
    m_slotRateSlider->setMaximum(max);
    if (parked)
        m_slotRateSlider->setValue(static_cast<int>(std::min<quint32>(m_slotRateAboveGui, max)));
    updateSlotRateLabel();
}

QCborMap OptionsDialog::storedNewsServer(const QCborMap& server) const
{
    // as UsenetBridge::storedServerPassword: by account id, else by host:port/user
    if (const QString id = server.value(QStringLiteral("accountId")).toString(); !id.isEmpty())
        for (const QCborMap& s : m_storedNewsServers)
            if (s.value(QStringLiteral("accountId")).toString() == id)
                return s;
    for (const QCborMap& s : m_storedNewsServers)
        if (std::ranges::all_of(std::array{QStringLiteral("host"), QStringLiteral("port"), QStringLiteral("user")},
                                [&](const QString& k) { return s.value(k).toVariant().toString() == server.value(k).toVariant().toString(); }))
            return s;
    return {};
}

OptionsDialog::StoredSecret OptionsDialog::storedPasswordState(const QCborMap& server) const
{
    const QCborMap stored = storedNewsServer(server);
    if (!(stored.isEmpty() ? server : stored).value(QStringLiteral("hasPassword")).toBool())
        return StoredSecret::None;
    if (stored.isEmpty())
        return StoredSecret::AskAgain;
    if (stored.value(QStringLiteral("host")).toString().compare(server.value(QStringLiteral("host")).toString(),
                                                                Qt::CaseInsensitive) != 0)
        return StoredSecret::NewAddress;
    const auto tls = [](const QCborMap& s) {
        const auto mode = static_cast<NntpTlsMode>(s.value(QStringLiteral("tls")).toInteger(int(NntpTlsMode::Implicit)));
        return mode == NntpTlsMode::Implicit || mode == NntpTlsMode::StartTls;
    };
    return tls(stored) && !tls(server) ? StoredSecret::AskAgain : StoredSecret::Kept;
}

void OptionsDialog::updateNewsServerPasswordHint()
{
    if (m_currentNewsServer < 0 || m_currentNewsServer >= m_newsServers.size())
        return;
    QCborMap s = m_newsServers.at(m_currentNewsServer);
    s.insert(QStringLiteral("host"), m_usenetHostEdit->text().trimmed());
    s.insert(QStringLiteral("tls"), m_usenetTlsCombo->currentIndex());
    s.insert(QStringLiteral("port"), m_usenetPortSpin->value());
    s.insert(QStringLiteral("user"), m_usenetUserEdit->text());
    QString hint;
    switch (storedPasswordState(s)) {
    case StoredSecret::None: hint = tr("(none set)"); break;
    case StoredSecret::Kept: hint = tr("(unchanged)"); break;
    case StoredSecret::NewAddress: hint = tr("(new address: please enter the password again)"); break;
    case StoredSecret::AskAgain: hint = tr("(please enter the password again)"); break;
    }
    m_usenetPassEdit->setPlaceholderText(hint);
}

QCborMap OptionsDialog::storedIndexer(const QCborMap& indexer) const
{
    // as storedIndexerKey() in the core: by name
    const auto key = [](const QCborMap& m) { return m.value(QStringLiteral("name")).toString().trimmed().toCaseFolded(); };
    const auto it = std::ranges::find_if(m_storedIndexers, [&, name = key(indexer)](const QCborMap& s) { return key(s) == name; });
    return it == m_storedIndexers.cend() ? QCborMap{} : *it;
}

OptionsDialog::StoredSecret OptionsDialog::storedKeyState(const QCborMap& indexer) const
{
    const QCborMap stored = storedIndexer(indexer);
    if (!(stored.isEmpty() ? indexer : stored).value(QStringLiteral("hasApiKey")).toBool())
        return StoredSecret::None;
    if (stored.isEmpty())
        return StoredSecret::AskAgain;   // renamed
    const auto origin = [](const QCborMap& m) {
        IndexerConfig c;
        c.url = m.value(QStringLiteral("url")).toString();
        const QUrl u = c.apiUrl();
        return std::tuple{u.scheme(), u.host(), u.port(u.scheme() == QLatin1StringView("https") ? 443 : 80)};
    };
    return origin(stored) == origin(indexer) ? StoredSecret::Kept : StoredSecret::NewAddress;
}

void OptionsDialog::updateIndexerKeyHint()
{
    if (m_currentIndexer < 0 || m_currentIndexer >= m_indexers.size())
        return;
    QCborMap ix = m_indexers.at(m_currentIndexer);
    ix.insert(QStringLiteral("name"), m_indexerNameEdit->text().trimmed());
    ix.insert(QStringLiteral("url"), m_indexerUrlEdit->text().trimmed());
    QString hint;
    switch (storedKeyState(ix)) {
    case StoredSecret::None: break;
    case StoredSecret::Kept: hint = tr("(a key is stored — leave empty to keep it)"); break;
    case StoredSecret::NewAddress: hint = tr("(new address: please enter the key again)"); break;
    case StoredSecret::AskAgain: hint = tr("(please enter the key again)"); break;
    }
    m_indexerApiKeyEdit->setPlaceholderText(hint);
}

Ipc::IpcMessage OptionsDialog::coreSettings() const
{
    Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
    req.append(QStringLiteral("nick"));
    req.append(m_nickEdit->text());

    // Connection page
    req.append(QStringLiteral("maxGraphDownloadRate"));
    req.append(static_cast<qint64>(m_capacityDownloadSpin->value()));
    req.append(QStringLiteral("maxGraphUploadRate"));
    req.append(static_cast<qint64>(m_capacityUploadSpin->value()));
    req.append(QStringLiteral("maxDownload"));
    req.append(static_cast<qint64>(m_downloadLimitCheck->isChecked() ? m_downloadLimitSlider->value() : 0));
    req.append(QStringLiteral("maxUpload"));
    req.append(static_cast<qint64>(m_uploadLimitCheck->isChecked() ? m_uploadLimitSlider->value() : 0));
    req.append(QStringLiteral("globalLimitUsenet"));
    req.append(m_limitUsenetCheck->isChecked());
    req.append(QStringLiteral("globalLimitBt"));
    req.append(m_limitBtCheck->isChecked());
    req.append(QStringLiteral("globalLimitHoster"));
    req.append(m_limitHosterCheck->isChecked());
    req.append(QStringLiteral("port"));
    req.append(static_cast<qint64>(m_tcpPortSpin->value()));
    req.append(QStringLiteral("udpPort"));
    req.append(static_cast<qint64>(udpPortValue()));
    req.append(QStringLiteral("randomizePortsAtStart"));
    req.append(m_randomPortsCheck->isChecked());
    req.append(QStringLiteral("randomPortMin"));
    req.append(static_cast<qint64>(m_randomPortMinSpin->value()));
    req.append(QStringLiteral("randomPortMax"));
    req.append(static_cast<qint64>(m_randomPortMaxSpin->value()));
    req.append(QStringLiteral("enableUPnP"));
    req.append(m_upnpCheck->isChecked());
    req.append(QStringLiteral("bindAddress"));
    req.append(comboSelection(m_bindInterfaceCombo));
    req.append(QStringLiteral("maxSourcesPerFile"));
    req.append(static_cast<qint64>(m_maxSourcesSpin->value()));
    req.append(QStringLiteral("maxConnections"));
    req.append(static_cast<qint64>(m_maxConnectionsSpin->value()));
    req.append(QStringLiteral("autoConnect"));
    req.append(m_autoConnectCheck->isChecked());
    req.append(QStringLiteral("reconnect"));
    req.append(m_reconnectCheck->isChecked());
    req.append(QStringLiteral("connectionChecker"));
    req.append(m_connCheckerCheck->isChecked());
    req.append(QStringLiteral("connectionCheckerUrl"));
    req.append(m_connCheckerUrlEdit->text().trimmed());
    req.append(QStringLiteral("showOverhead"));
    req.append(m_overheadCheck->isChecked());
    req.append(QStringLiteral("kadEnabled"));
    req.append(m_kadEnabledCheck->isChecked());
    req.append(QStringLiteral("schedulerEnabled"));
    req.append(m_schedEnabledCheck->isChecked());
    req.append(QStringLiteral("networkED2K"));
    req.append(m_ed2kEnabledCheck->isChecked());
    req.append(QStringLiteral("ipv6UsePrivacyAddress"));
    req.append(m_ipv6PrivacyAddressCheck->isChecked());

    // Server page
    req.append(QStringLiteral("safeServerConnect"));
    req.append(m_safeServerConnectCheck->isChecked());
    req.append(QStringLiteral("natTraversal"));
    req.append(m_natTraversalCheck->isChecked());
    req.append(QStringLiteral("natDialUnlistedServers"));
    req.append(m_natDialUnlistedCheck->isChecked());
    req.append(QStringLiteral("autoConnectStaticOnly"));
    req.append(m_autoConnectStaticOnlyCheck->isChecked());
    req.append(QStringLiteral("useServerPriorities"));
    req.append(m_useServerPrioritiesCheck->isChecked());
    req.append(QStringLiteral("addServersFromServer"));
    req.append(m_addServersFromServerCheck->isChecked());
    req.append(QStringLiteral("useUserSortedServerList"));
    req.append(m_useUserSortedServerListCheck->isChecked());
    req.append(QStringLiteral("addServersFromClients"));
    req.append(m_addServersFromClientsCheck->isChecked());
    req.append(QStringLiteral("deadServerRetries"));
    req.append(static_cast<qint64>(m_deadServerRetriesSpin->value()));
    req.append(QStringLiteral("removeDeadServers"));
    req.append(m_removeDeadServersCheck->isChecked());
    req.append(QStringLiteral("globalSearchMaxFiles"));
    req.append(static_cast<qint64>(m_globalSearchMaxFilesSpin->value()));
    req.append(QStringLiteral("autoUpdateServerList"));
    req.append(m_autoUpdateServerListCheck->isChecked());
    req.append(QStringLiteral("serverListURLs"));
    req.append(QCborArray::fromStringList(m_serverListURLs));
    req.append(QStringLiteral("smartLowIdCheck"));
    req.append(m_smartLowIdCheck->isChecked());
    req.append(QStringLiteral("serverPreferIPv6"));
    req.append(m_serverPreferIPv6Check->isChecked());
    req.append(QStringLiteral("reachabilityWatch"));
    req.append(m_reachabilityWatchCheck->isChecked());
    req.append(QStringLiteral("manualServerHighPriority"));
    req.append(m_manualHighPrioCheck->isChecked());

    // Proxy page
    req.append(QStringLiteral("proxyType"));
    req.append(static_cast<qint64>(m_proxyEnableCheck->isChecked() ? m_proxyTypeCombo->currentIndex() : 0));
    req.append(QStringLiteral("proxyHost"));
    req.append(m_proxyHostEdit->text());
    req.append(QStringLiteral("proxyPort"));
    req.append(static_cast<qint64>(m_proxyPortSpin->value()));
    req.append(QStringLiteral("proxyEnablePassword"));
    req.append(m_proxyAuthCheck->isChecked());
    req.append(QStringLiteral("proxyUser"));
    req.append(m_proxyUserEdit->text());
    req.append(QStringLiteral("proxyPassword"));
    req.append(m_proxyPasswordEdit->text());
    req.append(QStringLiteral("usenetUseProxy"));
    req.append(m_proxyUsenetCheck->isChecked());
    req.append(QStringLiteral("proxyDohUrls"));
    req.append(QCborArray::fromStringList(proxyDohCustomUrls()));
    const QString dohUrl = proxyDohUrlFromCombo();
    req.append(QStringLiteral("proxyDohUrl"));
    req.append(dohUrl.isEmpty() || isValidDohUrl(dohUrl) ? dohUrl : defaultDohUrl());

    // Directories page
    req.append(QStringLiteral("incomingDir"));
    req.append(m_incomingDirEdit->text());
    req.append(QStringLiteral("tempDirs"));
    req.append(QCborArray::fromStringList(tempDirsFromEdit()));
    req.append(QStringLiteral("sharedDirsEdit"));
    req.append(m_folderTreeModel->sharedDirsEdit().toCbor());

    // Files page (daemon-side)
    req.append(QStringLiteral("addNewFilesPaused"));
    req.append(m_addFilesPausedCheck->isChecked());
    req.append(QStringLiteral("useSaveLoadSources"));
    req.append(m_saveLoadSourcesCheck->isChecked());
    req.append(QStringLiteral("autoDownloadPriority"));
    req.append(m_autoDownloadPrioCheck->isChecked());
    req.append(QStringLiteral("autoSharedFilesPriority"));
    req.append(m_autoSharedFilesPrioCheck->isChecked());
    req.append(QStringLiteral("transferFullChunks"));
    req.append(m_transferFullChunksCheck->isChecked());
    req.append(QStringLiteral("previewPrio"));
    req.append(m_previewPrioCheck->isChecked());
    req.append(QStringLiteral("downloadSeeking"));
    req.append(m_downloadSeekingCheck->isChecked());
    req.append(QStringLiteral("previewSkipsGaps"));
    req.append(m_previewSkipsGapsCheck->isChecked());
    req.append(QStringLiteral("startNextPausedFile"));
    req.append(m_startNextPausedCheck->isChecked());
    req.append(QStringLiteral("startNextPausedFileSameCat"));
    req.append(m_preferSameCatCheck->isChecked());
    req.append(QStringLiteral("startNextPausedFileOnlySameCat"));
    req.append(m_onlySameCatCheck->isChecked());
    req.append(QStringLiteral("rememberDownloadedFiles"));
    req.append(m_rememberDownloadedCheck->isChecked());
    req.append(QStringLiteral("rememberCancelledFiles"));
    req.append(m_rememberCancelledCheck->isChecked());
    req.append(QStringLiteral("autoRenameToMajorityName"));
    req.append(m_autoRenameMajorityCheck->isChecked());
    req.append(QStringLiteral("watchSharedDirs"));
    req.append(m_watchSharedDirsCheck->isChecked());
    req.append(QStringLiteral("sharedDirsPollMinutes"));
    req.append(static_cast<qint64>(m_sharedDirsPollSpin->value()));
    req.append(QStringLiteral("seenFileIndex"));
    req.append(m_seenFileIndexCheck->isChecked());
    req.append(QStringLiteral("archivePasswords"));
    req.append(QCborArray::fromStringList(archivePasswordLines()));
    req.append(QStringLiteral("skippedShareExtensions"));
    req.append(QCborArray::fromStringList(skippedShareExtensionList()));
    req.append(QStringLiteral("archiveRecursiveExtract"));
    req.append(m_archiveRecursiveCheck->isChecked());

    // Notifications page (daemon-side)
    req.append(QStringLiteral("notifyOnLog"));
    req.append(m_notifyLogCheck->isChecked());
    req.append(QStringLiteral("notifyOnChat"));
    req.append(m_notifyChatCheck->isChecked());
    req.append(QStringLiteral("notifyOnChatMsg"));
    req.append(m_notifyChatMsgCheck->isChecked());
    req.append(QStringLiteral("notifyOnDownloadAdded"));
    req.append(m_notifyDownloadAddedCheck->isChecked());
    req.append(QStringLiteral("notifyOnDownloadFinished"));
    req.append(m_notifyDownloadFinishedCheck->isChecked());
    req.append(QStringLiteral("notifyOpenFinishedOnClick"));
    req.append(m_notifyOpenFinishedCheck->isChecked());
    req.append(QStringLiteral("notifyOnNewVersion"));
    req.append(m_notifyNewVersionCheck->isChecked());
    req.append(QStringLiteral("notifyOnUrgent"));
    req.append(m_notifyUrgentCheck->isChecked());
    req.append(QStringLiteral("notifyEmailEnabled"));
    req.append(m_emailEnabledCheck->isChecked());
    req.append(QStringLiteral("notifyEmailSmtpServer"));
    req.append(m_smtpServer);
    req.append(QStringLiteral("notifyEmailSmtpPort"));
    req.append(static_cast<qint64>(m_smtpPort));
    req.append(QStringLiteral("notifyEmailSmtpAuth"));
    req.append(static_cast<qint64>(m_smtpAuth));
    req.append(QStringLiteral("notifyEmailSmtpSecurity"));
    req.append(static_cast<qint64>(m_smtpSecurity));
    req.append(QStringLiteral("notifyEmailSmtpUser"));
    req.append(m_smtpUser);
    req.append(QStringLiteral("notifyEmailSmtpPassword"));
    req.append(m_smtpPassword);
    req.append(QStringLiteral("notifyEmailRecipient"));
    req.append(m_emailRecipientEdit->text());
    req.append(QStringLiteral("notifyEmailSender"));
    req.append(m_emailSenderEdit->text());

    // Messages and Comments page (daemon-side)
    req.append(QStringLiteral("msgOnlyFriends"));
    req.append(m_msgFriendsOnlyCheck->isChecked());
    req.append(QStringLiteral("enableSpamFilter"));
    req.append(m_advancedSpamFilterCheck->isChecked());
    req.append(QStringLiteral("useChatCaptchas"));
    req.append(m_requireCaptchaCheck->isChecked());
    req.append(QStringLiteral("messageFilter"));
    req.append(m_messageFilterEdit->text());
    req.append(QStringLiteral("commentFilter"));
    req.append(m_commentFilterEdit->text());

    // Security page (daemon-side)
    req.append(QStringLiteral("ipFilterEnabled"));
    req.append(m_ipFilterEnabledCheck->isChecked());
    req.append(QStringLiteral("filterServerByIP"));
    req.append(m_filterServersByIPCheck->isChecked());
    req.append(QStringLiteral("ipFilterLevel"));
    req.append(static_cast<qint64>(m_ipFilterLevelSpin->value()));
    req.append(QStringLiteral("viewSharedFilesAccess"));
    req.append(static_cast<qint64>(m_viewSharedGroup->checkedId()));
    req.append(QStringLiteral("ed3kBrowseAccess"));
    req.append(static_cast<qint64>(m_ed3kBrowseGroup->checkedId()));
    req.append(QStringLiteral("ed3kBrowseAnon"));
    req.append(m_ed3kBrowseAnonCheck->isChecked());
    req.append(QStringLiteral("cryptLayerSupported"));
    req.append(!m_cryptLayerDisableCheck->isChecked());
    req.append(QStringLiteral("cryptLayerRequested"));
    req.append(m_cryptLayerRequestedCheck->isChecked());
    req.append(QStringLiteral("cryptLayerRequired"));
    req.append(m_cryptLayerRequiredCheck->isChecked());
    req.append(QStringLiteral("natTraversalStrictObfuscation"));
    req.append(m_natTraversalStrictObfuscationCheck->isChecked());
    req.append(QStringLiteral("useSecureIdent"));
    req.append(m_useSecureIdentCheck->isChecked());
    req.append(QStringLiteral("enableSearchResultFilter"));
    req.append(m_enableSearchResultFilterCheck->isChecked());
    req.append(QStringLiteral("antiLeecher"));
    req.append(m_antiLeecherCheck->isChecked());
    req.append(QStringLiteral("antiLeecherLevel"));
    req.append(static_cast<qint64>(m_antiLeecherLevelCombo->currentIndex()));
    req.append(QStringLiteral("clientAnalyzer"));
    req.append(m_clientAnalyzerCheck->isChecked());
    req.append(QStringLiteral("ipFilterUpdateUrl"));
    req.append(urlPrefFieldValue(m_ipFilterUpdateUrlEdit,
                                 Preferences::kDefaultIpFilterUpdateUrl));
    req.append(QStringLiteral("ipFilterAutoUpdate"));
    req.append(m_ipFilterAutoUpdateCheck->isChecked());
    req.append(QStringLiteral("ipFilterUpdateDays"));
    req.append(static_cast<qint64>(m_ipFilterUpdateDaysSpin->value()));

    // Display page: IP2Country download (daemon-side)
    req.append(QStringLiteral("geoIpSource"));
    req.append(static_cast<qint64>(geoIpSourceSelection()));
    req.append(QStringLiteral("geoIpAccountId"));
    req.append(m_geoIpAccountEdit->text().trimmed());
    req.append(QStringLiteral("geoIpLicenseKey"));
    req.append(m_geoIpLicenseEdit->text().trimmed());
    req.append(QStringLiteral("geoIpAutoUpdate"));
    req.append(m_geoIpAutoUpdateCheck->isChecked());

    // Usenet page. The server list goes over SetNewsServers=721 instead --
    // it carries credentials and has its own keep-the-stored-password rule.
    req.append(QStringLiteral("usenetEnabled"));
    req.append(m_usenetEnabledCheck->isChecked());
    req.append(QStringLiteral("usenetSingleTransfer"));
    req.append(m_usenetSingleCheck->isChecked());
    req.append(QStringLiteral("usenetRetryIntervalSeconds"));
    req.append(static_cast<qint64>(m_usenetRetrySpin->value()));
    req.append(QStringLiteral("usenetDownloadSharePercent"));
    req.append(static_cast<qint64>(m_usenetShareSpin->value()));
    req.append(QStringLiteral("usenetMaxDownloadKb"));
    req.append(static_cast<qint64>(m_usenetMaxDownSpin->value()));
    req.append(QStringLiteral("usenetPar2Repair"));
    req.append(m_usenetPar2Check->isChecked());
    req.append(QStringLiteral("usenetPar2RenameFiles"));
    req.append(m_usenetRenameCheck->isChecked());
    req.append(QStringLiteral("usenetUnpack"));
    req.append(m_usenetUnpackCheck->isChecked());
    req.append(QStringLiteral("usenetDirectUnpack"));
    req.append(m_usenetDirectUnpackCheck->isChecked());
    req.append(QStringLiteral("usenetEncryptedPreview"));
    req.append(m_usenetEncryptedPreviewCheck->isChecked());
    req.append(QStringLiteral("usenetExternalUnpacker"));
    req.append(m_usenetUnpackerEdit->text().trimmed());
    req.append(QStringLiteral("usenetCleanupAfterUnpack"));
    req.append(m_usenetCleanupCheck->isChecked());
    req.append(QStringLiteral("usenetSfvCheck"));
    req.append(m_usenetSfvCheck->isChecked());
    req.append(QStringLiteral("usenetDirect"));
    req.append(m_usenetDirectCheck->isChecked());
    req.append(QStringLiteral("usenetShareFiles"));
    req.append(m_usenetShareCheck->isChecked());
    req.append(QStringLiteral("usenetUnrepairableAction"));
    req.append(static_cast<qint64>(m_usenetUnrepairableCombo->currentIndex()));
    req.append(QStringLiteral("usenetDeobfuscateNames"));
    req.append(m_usenetDeobfuscateCheck->isChecked());
    req.append(QStringLiteral("usenetPropagationDelayMinutes"));
    req.append(static_cast<qint64>(m_usenetPropagationSpin->value()));
    req.append(QStringLiteral("usenetEpisodeDupes"));
    req.append(static_cast<qint64>(m_usenetEpisodeDupesCombo->currentIndex()));
    req.append(QStringLiteral("usenetRetryOtherNzb"));
    req.append(m_usenetRetryOtherNzbCheck->isChecked());
    req.append(QStringLiteral("usenetUnwantedAction"));
    req.append(static_cast<qint64>(m_usenetUnwantedCombo->currentIndex()));
    req.append(QStringLiteral("usenetUnwantedExtensions"));
    req.append(m_usenetUnwantedEdit->text().trimmed());
    req.append(QStringLiteral("usenetHealthCheck"));
    req.append(static_cast<qint64>(m_usenetHealthCombo->currentIndex()));
    req.append(QStringLiteral("usenetHealthMinPercent"));
    req.append(static_cast<qint64>(m_usenetHealthMinSpin->value()));
    req.append(QStringLiteral("usenetAutoAddPaused"));
    req.append(m_usenetAutoPausedCheck->isChecked());
    req.append(QStringLiteral("usenetMetaSelectedFileOnly"));
    req.append(m_usenetSelectedFileOnlyCheck->isChecked());
    req.append(QStringLiteral("usenetWatchDir"));
    req.append(m_usenetWatchDirEdit->text().trimmed());
    req.append(QStringLiteral("usenetDownloadDir"));
    req.append(m_usenetDownloadDirEdit->text().trimmed());

    // Indexers page. The account list goes over SetIndexers=701 instead --
    // it carries API keys and has its own keep-the-stored-key rule.
    req.append(QStringLiteral("indexerResultLimit"));
    req.append(static_cast<qint64>(m_indexerLimitSpin->value()));
    req.append(QStringLiteral("indexerMaxPages"));
    req.append(static_cast<qint64>(m_indexerPagesSpin->value()));
    req.append(QStringLiteral("indexerTimeoutSeconds"));
    req.append(static_cast<qint64>(m_indexerTimeoutSpin->value()));
    req.append(QStringLiteral("indexerCapsRefreshDays"));
    req.append(static_cast<qint64>(m_indexerCapsRefreshSpin->value()));
    req.append(QStringLiteral("indexerEnhanceFeed"));
    req.append(m_feedEnhanceCheck->isChecked());
    req.append(QStringLiteral("indexerFeedFileLinks"));
    req.append(m_feedFileLinksCheck->isChecked());

#ifdef EMULE_HAVE_BITTORRENT
    // BitTorrent page
    req.append(QStringLiteral("btEnabled"));
    req.append(m_btEnabledCheck->isChecked());
    req.append(QStringLiteral("btSingleTransfer"));
    req.append(m_btSingleCheck->isChecked());
    req.append(QStringLiteral("btPeersInTransfers"));
    req.append(m_btPeersCheck->isChecked());
    req.append(QStringLiteral("btListenPort"));
    req.append(static_cast<qint64>(m_btPortSpin->value()));
    req.append(QStringLiteral("btDownloadDir"));
    req.append(m_btDownloadDirEdit->text().trimmed());
    req.append(QStringLiteral("btStopAfterMetadata"));
    req.append(m_btStopAfterMetadataCheck->isChecked());
    req.append(QStringLiteral("btDefaultTrackers"));
    req.append(QCborArray::fromStringList(m_btDefaultTrackers));
    req.append(QStringLiteral("btWatchDir"));
    req.append(m_btWatchDirEdit->text().trimmed());
    req.append(QStringLiteral("btShareMode"));
    req.append(qint64(m_btShareGroup->checkedId()));
    req.append(QStringLiteral("btMetaSelectedFileOnly"));
    req.append(m_btSelectedFileOnlyCheck->isChecked());
    req.append(QStringLiteral("btMaxDownloadKb"));
    req.append(static_cast<qint64>(m_btMaxDownSpin->value()));
    req.append(QStringLiteral("btMaxUploadKb"));
    req.append(static_cast<qint64>(m_btMaxUpSpin->value()));
    req.append(QStringLiteral("btDht"));
    req.append(m_btDhtCheck->isChecked());
    req.append(QStringLiteral("btLsd"));
    req.append(m_btLsdCheck->isChecked());
    req.append(QStringLiteral("btPex"));
    req.append(m_btPexCheck->isChecked());
    req.append(QStringLiteral("btAnnounceToAll"));
    req.append(m_btAnnounceToAllCheck->isChecked());
    req.append(QStringLiteral("btEncryption"));
    req.append(static_cast<qint64>(std::max(0, m_btEncryptionGroup->checkedId())));
    req.append(QStringLiteral("btMaxActiveDownloads"));
    req.append(static_cast<qint64>(m_btMaxActiveDownSpin->value()));
    req.append(QStringLiteral("btMaxActiveSeeds"));
    req.append(static_cast<qint64>(m_btMaxActiveSeedSpin->value()));
    req.append(QStringLiteral("btSeedRatioPercent"));
    req.append(static_cast<qint64>(qRound(m_btSeedRatioSpin->value() * 100.0)));
    req.append(QStringLiteral("btSeedTimeLimitMinutes"));
    req.append(static_cast<qint64>(m_btSeedTimeSpin->value()));
    req.append(QStringLiteral("btSeedMinSeeds"));
    req.append(static_cast<qint64>(m_btSeedMinSeedsSpin->value()));
    req.append(QStringLiteral("btPortMapping"));
    req.append(m_btPortMappingCheck->isChecked());
    req.append(QStringLiteral("btMaxConnections"));
    req.append(static_cast<qint64>(m_btMaxConnSpin->value()));
    req.append(QStringLiteral("btMaxConnectionsPerTorrent"));
    req.append(static_cast<qint64>(m_btMaxConnPerTorrentSpin->value()));
    req.append(QStringLiteral("btMaxUploads"));
    req.append(static_cast<qint64>(m_btMaxUploadsSpin->value()));
    req.append(QStringLiteral("btMaxUploadsPerTorrent"));
    req.append(static_cast<qint64>(m_btMaxUploadsPerTorrentSpin->value()));
    req.append(QStringLiteral("btDownloadSharePercent"));
    req.append(static_cast<qint64>(m_btDownShareSpin->value()));
    req.append(QStringLiteral("btUploadSharePercent"));
    req.append(static_cast<qint64>(m_btUpShareSpin->value()));
    m_btI2pPage->appendTo(req);
    m_btSecurityPage->appendTo(req);
#endif

    m_integrationsPage->appendTo(req);
    m_uploadsPage->appendTo(req);
    m_automationPage->appendTo(req);
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    m_hosterUploadPage->appendTo(req);
#endif

    // Web Interface page
    req.append(QStringLiteral("webServerEnabled"));
    req.append(m_webEnabledCheck->isChecked());
    req.append(QStringLiteral("webServerRestApiEnabled"));
    req.append(m_webRestApiCheck->isChecked());
    req.append(QStringLiteral("webServerMcpEnabled"));
    req.append(m_webMcpCheck->isChecked());
    req.append(QStringLiteral("webServerMcpReadOnly"));
    req.append(m_webMcpReadOnlyCheck->isChecked());
    req.append(QStringLiteral("webServerWebsitePlayground"));
    req.append(m_webPlaygroundCheck->isChecked());
    req.append(QStringLiteral("webServerGzipEnabled"));
    req.append(m_webGzipCheck->isChecked());
    req.append(QStringLiteral("webServerUPnP"));
    req.append(m_webUPnPCheck->isChecked());
    req.append(QStringLiteral("webServerPort"));
    req.append(static_cast<qint64>(m_webPortSpin->value()));
    // An address that does not parse is not sent; the stored one stays.
    if (const QString listen = comboSelection(m_webListenCombo);
        listen.isEmpty() || !QHostAddress(listen).isNull()) {
        req.append(QStringLiteral("webServerListenAddress"));
        req.append(listen);
    }
    req.append(QStringLiteral("webServerTemplatePath"));
    req.append(m_webTemplateEdit->text());
    req.append(QStringLiteral("webServerSessionTimeout"));
    req.append(static_cast<qint64>(m_webSessionTimeoutSpin->value()));
    req.append(QStringLiteral("webServerHttpsEnabled"));
    req.append(m_webHttpsCheck->isChecked());
    req.append(QStringLiteral("webServerCertPath"));
    req.append(m_webCertEdit->text());
    req.append(QStringLiteral("webServerKeyPath"));
    req.append(m_webKeyEdit->text());
    req.append(QStringLiteral("webServerApiKey"));
    req.append(m_webApiKeyEdit->text());
    // Only send password if user typed something (hash it SHA-256 before sending)
    if (!m_webAdminPasswordEdit->text().isEmpty()) {
        QByteArray hash = QCryptographicHash::hash(
            m_webAdminPasswordEdit->text().toUtf8(), QCryptographicHash::Sha256);
        req.append(QStringLiteral("webServerAdminPassword"));
        req.append(QString::fromLatin1(hash.toHex()));
    }
    req.append(QStringLiteral("webServerAdminAllowHiLevFunc"));
    req.append(m_webAdminHiLevCheck->isChecked());
    req.append(QStringLiteral("webServerGuestEnabled"));
    req.append(m_webGuestEnabledCheck->isChecked());
    if (!m_webGuestPasswordEdit->text().isEmpty()) {
        QByteArray hash = QCryptographicHash::hash(
            m_webGuestPasswordEdit->text().toUtf8(), QCryptographicHash::Sha256);
        req.append(QStringLiteral("webServerGuestPassword"));
        req.append(QString::fromLatin1(hash.toHex()));
    }

    // Statistics page
    req.append(QStringLiteral("graphsUpdateSec"));
    req.append(static_cast<qint64>(m_statsGraphUpdateSlider->value()));
    req.append(QStringLiteral("statsAverageMinutes"));
    req.append(static_cast<qint64>(m_statsAvgTimeSlider->value()));
    req.append(QStringLiteral("statsUpdateSec"));
    req.append(static_cast<qint64>(m_statsTreeUpdateSlider->value()));
    req.append(QStringLiteral("fillGraphs"));
    req.append(m_statsFillGraphsCheck->isChecked());
    req.append(QStringLiteral("statsConnectionsMax"));
    req.append(static_cast<qint64>(m_statsYScaleSpin->value()));
    {
        static constexpr int ratioValues[] = {1, 2, 3, 4, 5, 10, 20};
        int ri = m_statsRatioCombo->currentIndex();
        req.append(QStringLiteral("statsConnectionsRatio"));
        req.append(static_cast<qint64>(ri >= 0 && ri < 7 ? ratioValues[ri] : 3));
    }

    // Extended page
    req.append(QStringLiteral("maxConsPerFive"));
    req.append(static_cast<qint64>(m_maxConPerFiveSpin->value()));
    req.append(QStringLiteral("maxHalfConnections"));
    req.append(static_cast<qint64>(m_maxHalfOpenSpin->value()));
    req.append(QStringLiteral("maxServedBuddies"));
    req.append(static_cast<qint64>(m_maxServedBuddiesSpin->value()));
    req.append(QStringLiteral("serverKeepAliveTimeout"));
    req.append(static_cast<qint64>(m_serverKeepAliveSpin->value()) * 60000); // min to ms
    req.append(QStringLiteral("filterLANIPs"));
    req.append(m_filterLANIPsCheck->isChecked());
    req.append(QStringLiteral("checkDiskspace"));
    req.append(m_checkDiskspaceCheck->isChecked());
    req.append(QStringLiteral("minFreeDiskSpace"));
    req.append(static_cast<qint64>(m_minFreeDiskSpaceSpin->value()) * 1024 * 1024); // MB to bytes
    req.append(QStringLiteral("logToDiskCore"));
    req.append(m_logToDiskCoreCheck->isChecked());
    req.append(QStringLiteral("logToDiskGui"));
    req.append(m_logToDiskGuiCheck->isChecked());
    req.append(QStringLiteral("verbose"));
    req.append(m_verboseCheck->isChecked());
    req.append(QStringLiteral("closeUPnPOnExit"));
    req.append(m_closeUPnPCheck->isChecked());
    req.append(QStringLiteral("portMapProtocols"));
    req.append(static_cast<qint64>(portMapProtocolMask()));
    req.append(QStringLiteral("portMapIPv6"));
    req.append(m_portMapIPv6Check->isChecked());
    req.append(QStringLiteral("portMapLeaseSecs"));
    req.append(static_cast<qint64>(m_portMapLeaseSpin->value()));
    req.append(QStringLiteral("fileBufferSize"));
    req.append(static_cast<qint64>(m_fileBufferSlider->value()) * 16384); // slider to bytes
    req.append(QStringLiteral("useCreditSystem"));
    req.append(m_useCreditSystemCheck->isChecked());
    req.append(QStringLiteral("rememberUploadQueue"));
    req.append(m_rememberUploadQueueCheck->isChecked());
    req.append(QStringLiteral("a4afSaveCpu"));
    req.append(m_a4afSaveCpuCheck->isChecked());
    req.append(QStringLiteral("disableEd2k"));
    req.append(m_disableEd2kCheck->isChecked());
    req.append(QStringLiteral("autoArchivePreviewStart"));
    req.append(!m_disableArchPreviewCheck->isChecked());
    req.append(QStringLiteral("ed2kHostname"));
    req.append(m_ed2kHostnameEdit->text());
    req.append(QStringLiteral("ed2kLinkAdvertiseIPv6"));
    req.append(m_ed2kLinkAdvertiseIPv6Check->isChecked());
    req.append(QStringLiteral("showExtControls"));
    req.append(m_showExtControlsCheck->isChecked());
    req.append(QStringLiteral("commitFiles"));
    req.append(static_cast<qint64>(m_commitFilesGroup->checkedId()));
    req.append(QStringLiteral("hashingDiskLoad"));
    req.append(static_cast<qint64>(m_hashingDiskLoadSpin->value()));
    req.append(QStringLiteral("extractMetaData"));
    req.append(static_cast<qint64>(m_extractMetaDataGroup->checkedId()));
    req.append(QStringLiteral("logSourceExchange"));
    req.append(m_logSourceExchangeCheck->isChecked());
    req.append(QStringLiteral("serverVerboseLog"));
    req.append(m_serverVerboseCheck->isChecked());
    req.append(QStringLiteral("btVerboseLog"));
    req.append(m_btVerboseCheck->isChecked());
    req.append(QStringLiteral("btPeerConnectLog"));
    req.append(m_btPeerConnectCheck->isChecked());
    req.append(QStringLiteral("hosterVerboseLog"));
    req.append(m_hosterVerboseCheck->isChecked());
    req.append(QStringLiteral("ed3kVerboseLog"));
    req.append(m_ed3kVerboseCheck->isChecked());
    req.append(QStringLiteral("usenetVerboseLog"));
    req.append(m_usenetVerboseCheck->isChecked());
    req.append(QStringLiteral("sharedFilesVerboseLog"));
    req.append(m_sharedFilesVerboseCheck->isChecked());
    req.append(QStringLiteral("ussVerboseLog"));
    req.append(m_ussVerboseCheck->isChecked());
    req.append(QStringLiteral("logBannedClients"));
    req.append(m_logBannedClientsCheck->isChecked());
    req.append(QStringLiteral("logRatingDescReceived"));
    req.append(m_logRatingDescCheck->isChecked());
    req.append(QStringLiteral("logSecureIdent"));
    req.append(m_logSecureIdentCheck->isChecked());
    req.append(QStringLiteral("logFilteredIPs"));
    req.append(m_logFilteredIPsCheck->isChecked());
    req.append(QStringLiteral("logFileSaving"));
    req.append(m_logFileSavingCheck->isChecked());
    req.append(QStringLiteral("logA4AF"));
    req.append(m_logA4AFCheck->isChecked());
    req.append(QStringLiteral("logUlDlEvents"));
    req.append(m_logUlDlEventsCheck->isChecked());
    req.append(QStringLiteral("logRawSocketPackets"));
    req.append(m_logRawSocketPacketsCheck->isChecked());
    req.append(QStringLiteral("logMemoryUsage"));
    req.append(m_logMemoryUsageCheck->isChecked());
    req.append(QStringLiteral("logWebServer"));
    req.append(m_logWebServerCheck->isChecked());
    req.append(QStringLiteral("logPublicIP"));
    req.append(m_logPublicIPCheck->isChecked());
    req.append(QStringLiteral("logFakeCheckShared"));
    req.append(m_logFakeCheckSharedCheck->isChecked());
    req.append(QStringLiteral("enableIpcLog"));
    req.append(m_enableIpcLogCheck->isChecked());
    req.append(QStringLiteral("showUsenetLog"));
    req.append(m_showUsenetLogCheck->isChecked());
    req.append(QStringLiteral("startCoreWithConsole"));
    req.append(m_startCoreWithConsoleCheck->isChecked());
    // USS
    req.append(QStringLiteral("dynUpEnabled"));
    req.append(m_dynUpEnabledCheck->isChecked());
    req.append(QStringLiteral("minUpload"));
    req.append(static_cast<qint64>(m_dynUpMinUploadSpin->value()));
    req.append(QStringLiteral("dynUpPingTolerance"));
    req.append(static_cast<qint64>(m_dynUpPingToleranceSpin->value()));
    req.append(QStringLiteral("dynUpPingToleranceMs"));
    req.append(static_cast<qint64>(m_dynUpPingToleranceMsSpin->value()));
    req.append(QStringLiteral("dynUpUseMillisecondPingTolerance"));
    req.append(m_dynUpRadioMs->isChecked());
    req.append(QStringLiteral("dynUpGoingUpDivider"));
    req.append(static_cast<qint64>(m_dynUpGoingUpSpin->value()));
    req.append(QStringLiteral("dynUpGoingDownDivider"));
    req.append(static_cast<qint64>(m_dynUpGoingDownSpin->value()));
    req.append(QStringLiteral("dynUpNumberOfPings"));
    req.append(static_cast<qint64>(m_dynUpNumPingsSpin->value()));
    req.append(QStringLiteral("queueSize"));
    req.append(static_cast<qint64>(m_queueSizeSlider->value()) * 100); // slider to count
    req.append(QStringLiteral("uploadSlotTargetRate"));
    req.append(static_cast<qint64>(slotRateValue()));
    req.append(QStringLiteral("uploadUnderfillSlots"));
    req.append(m_underfillSlotsCheck->isChecked());

    req.append(QStringLiteral("allocFullFile"));
    req.append(m_allocFullFileCheck->isChecked());
#ifdef Q_OS_WIN
    req.append(QStringLiteral("sparsePartFiles"));
    req.append(m_sparsePartFilesCheck->isChecked());
    req.append(QStringLiteral("resolveShellLinks"));
    req.append(m_resolveShellLinksCheck->isChecked());
    req.append(QStringLiteral("multiUserSharing"));
    req.append(static_cast<qint64>(m_multiUserSharingGroup->checkedId()));
#endif

    // GUI-only settings (synced to daemon for YAML persistence)
    // General page
    req.append(QStringLiteral("promptOnExit"));
    req.append(m_promptOnExitCheck->isChecked());
    req.append(QStringLiteral("startMinimized"));
    req.append(m_startMinimizedCheck->isChecked());
    req.append(QStringLiteral("showSplashScreen"));
    req.append(m_showSplashCheck->isChecked());
    req.append(QStringLiteral("enableOnlineSignature"));
    req.append(m_enableOnlineSigCheck->isChecked());
#ifdef Q_OS_WIN
    req.append(QStringLiteral("enableMiniMule"));
    req.append(m_enableMiniMuleCheck->isChecked());
#endif
    req.append(QStringLiteral("preventStandby"));
    req.append(m_preventStandbyCheck->isChecked());
    req.append(QStringLiteral("versionCheckEnabled"));
    req.append(m_versionCheckBox->isChecked());
    req.append(QStringLiteral("versionCheckDays"));
    req.append(static_cast<qint64>(m_versionCheckDaysSpin->value()));
    req.append(QStringLiteral("bringToFrontOnLinkClick"));
    req.append(m_bringToFrontCheck->isChecked());
    req.append(QStringLiteral("language"));
    req.append(m_langCombo->currentData().toString());
    req.append(QStringLiteral("startWithOS"));
    req.append(m_startWithOSCheck->isChecked());

    // Display page
    req.append(QStringLiteral("depth3D"));
    req.append(static_cast<qint64>(m_depth3DSlider->value()));
    req.append(QStringLiteral("tooltipDelay"));
    req.append(static_cast<qint64>(m_tooltipDelaySpin->value()));
    req.append(QStringLiteral("showTrayIcon"));
    req.append(m_showTrayIconCheck->isChecked());
    req.append(QStringLiteral("minimizeToTray"));
    req.append(m_minimizeToTrayCheck->isChecked());
    req.append(QStringLiteral("closeToTray"));
    req.append(m_closeToTrayCheck->isChecked());
    req.append(QStringLiteral("transferDoubleClick"));
    req.append(m_transferDoubleClickCheck->isChecked());
    req.append(QStringLiteral("showDwlPercentage"));
    req.append(m_showDwlPercentageCheck->isChecked());
    req.append(QStringLiteral("downloadBarMode"));
    req.append(static_cast<qint64>(m_downloadBarModeCombo->currentIndex()));
    req.append(QStringLiteral("simpleUploadBar"));
    req.append(m_simpleUploadBarCheck->isChecked());
    req.append(QStringLiteral("showNetworkNames"));
    req.append(m_showNetworkNamesCheck->isChecked());
    req.append(QStringLiteral("dateFormat"));   // web interface dates
    req.append(static_cast<qint64>(m_dateFormatCombo->currentIndex()));
    req.append(QStringLiteral("showActiveDownloadsBold"));
    req.append(m_showActiveDownloadsBoldCheck->isChecked());
    req.append(QStringLiteral("showRatesInTitle"));
    req.append(m_showRatesInTitleCheck->isChecked());
    req.append(QStringLiteral("showStatusBarFreeSpace"));
    req.append(m_showStatusBarFreeSpaceCheck->isChecked());
    req.append(QStringLiteral("showStatusBarSessionTotals"));
    req.append(m_showStatusBarSessionTotalsCheck->isChecked());
    req.append(QStringLiteral("showCatTabInfos"));
    req.append(m_showCatTabInfosCheck->isChecked());
    req.append(QStringLiteral("categoryTabLimit"));
    req.append(static_cast<qint64>(m_categoryListCheck->isChecked() ? m_categoryTabLimitSpin->value() : 0));
    req.append(QStringLiteral("categoryListGroups"));
    req.append(m_categoryListGroupsCheck->isChecked());
    req.append(QStringLiteral("autoRemoveFinishedDownloads"));
    req.append(m_autoRemoveFinishedCheck->isChecked());
    req.append(QStringLiteral("showTransToolbar"));
    req.append(m_showTransToolbarCheck->isChecked());
    req.append(QStringLiteral("showSpeedGraph"));
    req.append(m_showSpeedGraphCheck->isChecked());
    req.append(QStringLiteral("speedGraphTimeRangeMin"));
    req.append(static_cast<qint64>(m_speedGraphTimeSpin->value()));
    req.append(QStringLiteral("storeSearches"));
    req.append(m_storeSearchesCheck->isChecked());
    req.append(QStringLiteral("disableKnownClientList"));
    req.append(m_disableKnownClientListCheck->isChecked());
    req.append(QStringLiteral("disableQueueList"));
    req.append(m_disableQueueListCheck->isChecked());
    req.append(QStringLiteral("useAutoCompletion"));
    req.append(m_useAutoCompletionCheck->isChecked());
    req.append(QStringLiteral("useOriginalIcons"));
    req.append(m_useOriginalIconsCheck->isChecked());
    req.append(QStringLiteral("logFont"));
    req.append(m_currentLogFont);

    // Files page (GUI-only)
    req.append(QStringLiteral("watchClipboard4ED2KLinks"));
    req.append(m_watchClipboardCheck->isChecked());
    req.append(QStringLiteral("useAdvancedCalcRemainingTime"));
    req.append(m_advancedCalcRemainingCheck->isChecked());
    req.append(QStringLiteral("videoPlayerCommand"));
    req.append(m_videoPlayerCmdEdit->text());
    req.append(QStringLiteral("videoPlayerArgs"));
    req.append(m_videoPlayerArgsEdit->text());
    req.append(QStringLiteral("autoCleanupFilenames"));
    req.append(m_autoCleanupFilenamesCheck->isChecked());
    req.append(QStringLiteral("filenameCleanups"));
    req.append(m_filenameCleanups);

    // Notifications page (GUI-side)
    req.append(QStringLiteral("notifySoundType"));
    req.append(static_cast<qint64>(m_soundGroup->checkedId()));
    req.append(QStringLiteral("notifySoundFile"));
    req.append(m_soundFileEdit->text());

    // IRC page
    req.append(QStringLiteral("ircServer"));
    req.append(m_ircServerEdit->text());
    req.append(QStringLiteral("ircNick"));
    req.append(m_ircNickEdit->text());
    req.append(QStringLiteral("ircUseChannelFilter"));
    req.append(m_ircUseChannelFilterCheck->isChecked());
    req.append(QStringLiteral("ircChannelFilter"));
    req.append(m_ircChannelFilterNameEdit->text() + QLatin1Char('|')
        + QString::number(m_ircChannelFilterUsersSpin->value()));
    req.append(QStringLiteral("ircUsePerform"));
    req.append(m_ircUsePerformCheck->isChecked());
    req.append(QStringLiteral("ircPerformString"));
    req.append(m_ircPerformEdit->text());
    for (const IrcTreeOption& opt : kIrcTreeOptions) {
        if (!opt.get)
            continue;
        req.append(QString::fromLatin1(opt.key));
        req.append(ircTreeItem(opt.key)->checkState(0) == Qt::Checked);
    }

    // Messages page (GUI-only)
    req.append(QStringLiteral("showSmileys"));
    req.append(m_showSmileysCheck->isChecked());
    req.append(QStringLiteral("indicateRatings"));
    req.append(m_indicateRatingsCheck->isChecked());
    req.append(QStringLiteral("chatSound"));
    req.append(m_chatSoundCheck->isChecked());
    req.append(QStringLiteral("chatAlert"));
    req.append(static_cast<qint64>(m_chatAlertCombo->currentData().toInt()));
    req.append(QStringLiteral("chatUnreadBadge"));
    req.append(m_chatUnreadBadgeCheck->isChecked());
    req.append(QStringLiteral("chatWebLinks"));
    req.append(m_chatWebLinksCheck->isChecked());
    req.append(QStringLiteral("chatModStar"));
    req.append(m_chatModStarCheck->isChecked());
    req.append(QStringLiteral("chatRoomPrivateMessages"));
    req.append(m_chatRoomPrivateCheck->isChecked());
    req.append(QStringLiteral("chatRoomMedia"));
    req.append(m_chatRoomMediaCheck->isChecked());
    req.append(QStringLiteral("chatRoomVideos"));
    req.append(m_chatRoomVideosCheck->isChecked());

    // ed3k group (Ed3kOptionsPages)
    m_ed3kPages->appendTo(req);
    if (m_ed3kPages->portJoined()) {   // ed3k on the one eD2K port (§14.1)
        req.append(QStringLiteral("ed3kUdpPort"));
        req.append(static_cast<qint64>(m_tcpPortSpin->value()));
    }
    return req;
}

bool OptionsDialog::sendCoreSettings()
{
    if (!m_ipc->isConnected())
        return !hasUnsavedCoreChanges();

    // An address that does not parse is not sent; the stored one stays.
    if (const QString listen = comboSelection(m_webListenCombo);
        !listen.isEmpty() && QHostAddress(listen).isNull()) {
        QMessageBox::warning(this, tr("Web Interface"),
                             tr("\"%1\" is not an IP address. The listen address was not changed.")
                                 .arg(listen));
    }

    Ipc::IpcMessage req = coreSettings();
    const QHash<QString, QCborValue> sent = settingsByKey(req);
    if (!m_coreValuesShown) {
        // The pages were filled from the GUI's copy, which may be old: only the edits go out
        Ipc::IpcMessage edits(Ipc::IpcMsgType::SetPreferences);
        for (const auto& [key, value] : sent.asKeyValueRange()) {
            if (m_savedSettings.value(key) != value) {
                edits.append(key);
                edits.append(value);
            }
        }
        if (edits.fieldCount() == 0)
            return true;
        req = std::move(edits);
    }
    thePrefs.setServerListURLs(m_serverListURLs);   // the Servers panel drop-down shows it
    const SharedDirsEdit sharedEdit = m_folderTreeModel->sharedDirsEdit();
    m_folderTreeModel->sharedDirsSent();
    const CoreLists lists = coreLists();

    // After OK the dialog is hidden: the notices then go to its parent
    const int seq = m_ipc->sendRequest(std::move(req), [self = QPointer<OptionsDialog>(this),
                                        owner = QPointer<QWidget>(parentWidget()),
                                        ipc = QPointer<IpcClient>(m_ipc), sent, lists, sharedEdit](
                                           const Ipc::IpcMessage& resp) {
        QWidget* const shownOn = self && self->isVisible() ? self.data() : owner.data();
        showPortChangeResult(shownOn, resp, [ipc] {
            if (ipc)
                ipc->sendRestart();
        });
        const bool stored = showPrefSaveResult(shownOn, resp);
        if (self && stored) {
            self->m_savedSettings = sent;
            self->m_savedSettings.insert(QStringLiteral("sharedDirsEdit"), SharedDirsEdit{.dirs = sharedEdit.dirs, .base = sharedEdit.dirs}.toCbor());
            self->m_savedLists = lists;
        } else if (self) {
            self->m_applyBtn->setEnabled(true);   // can be tried again
            if (!resp.isValid())
                self->m_folderTreeModel->sharedDirsNotTaken(sharedEdit);
        }
        // Mirror the daemon's values: the daemon-side keys above only went over
        // IPC, so GUI checks like the preview-parts menu item read stale copies (#96)
        if (!ipc || !resp.isValid() || !resp.fieldBool(0))
            return;
        Ipc::IpcMessage get(Ipc::IpcMsgType::GetPreferences);
        ipc->sendRequest(std::move(get), [ipc](const Ipc::IpcMessage& prefs) {
            if (!prefs.isValid() || !prefs.fieldBool(0))
                return;
            thePrefs.updateFromCbor(prefs.fieldMap(1));
            if (ipc)
                emit ipc->preferencesMirrored();
            // a network switched on or off claims or drops its file types (#121)
            if (theUiState.firstStartWizardDone())
                applyDesktopIntegration();
        });
    });
    if (seq >= 0)
        return true;
    m_folderTreeModel->sharedDirsNotTaken(sharedEdit);
    return false;   // dropped while a box above was open
}

bool OptionsDialog::hasUnsavedCoreChanges()
{
    return settingsByKey(coreSettings()) != m_savedSettings || coreLists() != m_savedLists
           || !m_tunnelPeersRemoved.isEmpty();
}

OptionsDialog::CoreLists OptionsDialog::coreLists()
{
    applyScheduleDetails();   // the open rows count without their own Apply
    applyNewsServerDetails();
    applyIndexerDetails();
    applyFeedDetails();
    return {m_schedEnabledCheck->isChecked(), m_schedEntries, m_newsServers, m_indexers, m_feeds};
}

void OptionsDialog::showCoreValues(const QCborMap& prefs)
{
    m_loading = true;
    fillDaemonSettings(prefs);
    m_loading = false;
    m_coreValuesShown = true;
    m_savedSettings = settingsByKey(coreSettings());
    m_applyBtn->setEnabled(false);
}

void OptionsDialog::loadMissingCoreValues()
{
    // opened while the core was away
    if (!m_schedulesLoaded)
        loadSchedulerData();
    if (!m_newsServersLoaded)
        loadNewsServers();
    if (!m_indexersLoaded)
        loadIndexers();
    if (!m_feedsLoaded)
        loadFeeds();
    if (m_coreValuesShown)
        return;
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetPreferences),
                       [self = QPointer<OptionsDialog>(this)](const Ipc::IpcMessage& prefs) {
        // edits stay as typed: then only they are sent (sendCoreSettings)
        if (self && prefs.isValid() && prefs.fieldBool(0) && !prefs.fieldMap(1).isEmpty()
            && !self->m_applyBtn->isEnabled() && !self->m_checking)
            self->showCoreValues(prefs.fieldMap(1));
    });
}

void OptionsDialog::showLimitTip(const QSlider* slider)
{
    // no upload limit: the core takes the line capacity as the base
    const bool upLimited = m_uploadLimitCheck->isChecked();
    const int up = upLimited ? m_uploadLimitSlider->value() : m_capacityUploadSpin->value();
    showDragSpeed(slider, slider->value(),
                  ratioNote(static_cast<uint32>(up), upLimited && m_downloadLimitCheck->isChecked()));
}

} // namespace eMule
