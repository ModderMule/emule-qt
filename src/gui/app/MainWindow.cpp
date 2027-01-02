#include "pch.h"
#include "app/MainWindow.h"

#ifdef Q_OS_WIN
#include "app/MiniMuleWidget.h"
#endif
#include "app/AppConfig.h"
#include "app/AppIcon.h"
#include "app/CoreAttachment.h"
#include "app/Ed2kSchemeHandler.h"
#include "app/IpcClient.h"
#include "app/SkinColors.h"
#include "app/ToolbarButtonSizer.h"
#include "app/TrayMenuManager.h"
#include "app/SkinInstaller.h"
#include "app/VersionChecker.h"
#include "app/ClickNLoadServer.h"
#include "app/UiState.h"
#include "controls/LogWidget.h"
#include "controls/SpeedGraph.h"
#include "controls/SpeedLimitPopup.h"
#include "controls/SpeedLimitWidget.h"
#include "controls/TrayMeterIcon.h"
#include "dialogs/SkinBrowserDialog.h"
#include "dialogs/NetworkInfoDialog.h"
#include "utils/AsyncMessageBox.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/FileDialogs.h"
#include "utils/RichTextCopy.h"
#include "dialogs/ImportDownloadsDialog.h"
#include "dialogs/IPFilterDialog.h"
#include "dialogs/FirstStartWizard.h"
#include "dialogs/BugReportDialog.h"
#include "dialogs/OptionsDialog.h"
#include "dialogs/VpnPromo.h"
#include "panels/IrcPanel.h"
#include "panels/Ed3kKadPanel.h"
#include "panels/KadPanel.h"
#include "panels/MessagesPanel.h"
#include "panels/SearchPanel.h"
#include "panels/ServerPanel.h"
#include "panels/SharedFilesPanel.h"
#include "panels/StatisticsPanel.h"
#include "panels/TransferPanel.h"
#ifdef EMULE_HAVE_BITTORRENT
#include "panels/TorrentPanel.h"
#endif
#ifdef EMULE_HAVE_HOSTER_JD
#include "panels/HosterPanel.h"
#endif
#include "panels/UsenetPanel.h"
#include "utils/ContainerDrop.h"
#include "utils/Ed3kFolderFile.h"

#include "IpcMessage.h"
#include "net/BindAddress.h"
#include "prefs/Preferences.h"
#include "utils/MediaSniff.h"
#include "utils/WebServices.h"
#include "utils/Log.h"
#include "protocol/ED2KLink.h"
#include "utils/Clipboard.h"
#include "utils/WebShareLink.h"
#include "utils/Appearance.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/FileMissingNotice.h"
#include "utils/IpcFeedback.h"
#include "utils/PanelPoller.h"
#include "utils/PreviewLauncher.h"
#include "utils/NzbDrop.h"
#include "utils/LinkDrop.h"
#ifdef EMULE_HAVE_BITTORRENT
#include "utils/TorrentLinks.h"
#endif
#include "utils/BadgeIcons.h"
#include "utils/StatusBarNotifier.h"
#include "utils/AppActivation.h"
#include "utils/StringUtils.h"
#include "dialogs/FolderPickerDialog.h"
#include "utils/TaskbarProgress.h"
#include "utils/TrayIconWin.h"

#include "dialogs/PasteLinksDialog.h"
#include "dialogs/TextFileEditDialog.h"
#include "dialogs/ToolbarCustomizeDialog.h"
#include "app/SkinIcons.h"
#include "utils/ModalHost.h"
#include "utils/ArgStr.h"

#include <QAction>
#include <QMimeData>
#include <QDropEvent>
#include <QShowEvent>
#include <QWindow>
#include <QWindowStateChangeEvent>
#include <QDragMoveEvent>
#include <QDragEnterEvent>
#include <QActionGroup>
#include <QAbstractButton>
#include <QHash>
#include <QApplication>
#include <QPushButton>
#include <QTreeView>
#include <QClipboard>
#include <QCborArray>
#include <QCheckBox>
#include <QDesktopServices>
#include <QRegularExpression>
#include <QTimer>
#include <QCursor>
#include <QDir>
#include <QFont>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QFile>
#include <QPointer>
#include <QShortcut>
#include <QSoundEffect>
#include <QScrollArea>
#include <QStackedWidget>
#include <QStatusBar>
#include <QStyle>
#include <QSystemTrayIcon>
#include <QToolBar>
#include <QToolButton>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <utility>
#include "utils/DateTimeFormat.h"

namespace eMule {

namespace {
bool s_quitWithoutPrompt = false;   // set by quitWithoutPrompt()
bool s_exitConfirmed = false;       // closeEvent accepted: exitConfirmed()

#ifdef Q_OS_MACOS
// Qt's Cocoa tray deletes the entry from Notification Center after msecs; 0 keeps it (#303)
constexpr int kPopupMs = 0;
#else
constexpr int kPopupMs = 5000;   // Linux D-Bus: 0 would mean "never expire"
#endif
constexpr qint64 kFreshPopupMs = 10000;   // mac: click this soon = the banner of the latest pop-up

/// Files matching @p filters in @p dir and one folder below (downloaded skin bundles)
QStringList skinFilesIn(const QString& dir, const QStringList& filters)
{
    QStringList out;
    const QDir root(dir);
    for (const QString& f : root.entryList(filters, QDir::Files, QDir::Name))
        out << root.filePath(f);
    for (const QString& sub : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        const QDir d(root.filePath(sub));
        for (const QString& f : d.entryList(filters, QDir::Files, QDir::Name))
            out << d.filePath(f);
    }
    return out;
}

bool isWaylandPlatform()
{
    return QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
}
} // namespace

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
{
    setWindowTitle(tr("eMule Qt v%1").arg(QApplication::applicationVersion()));

    // A .nzb or .torrent dropped anywhere on the window is queued, whichever tab is up.
    setAcceptDrops(true);

    Ed2kLinkImporter::setOtherLinkHandler(
        [self = QPointer<MainWindow>(this)](const Ed2kLinkImporter::OtherLinks& links,
                                            QWidget* parent) {
            if (self)
                self->handleOtherEd2kLinks(links, parent);
        });
#ifdef EMULE_HAVE_BITTORRENT
    // BitTorrent magnets pasted among eD2K links go to the Torrents tab
    Ed2kLinkImporter::setTorrentLinkHandler(
        [self = QPointer<MainWindow>(this)](const QStringList& magnets, QWidget*) {
            if (!self || !self->m_torrentPanel || !self->requireBitTorrent())
                return;
            self->switchToTab(TabTorrents);
            self->m_torrentPanel->addMagnets(magnets);
        });
    // .torrent files fetched for search rows, likewise
    Ed2kLinkImporter::setTorrentFileHandler(
        [self = QPointer<MainWindow>(this)](const QString& name, const QByteArray& torrentData,
                                            const QList<int>& wantedFiles, QWidget*) {
            if (!self || !self->m_torrentPanel || !self->requireBitTorrent())
                return;
            self->switchToTab(TabTorrents);
            self->m_torrentPanel->addTorrentData(name, torrentData, wantedFiles);
        });
    // search rows hand torrents over only while the engine runs
    Ed2kLinkImporter::setTorrentsReady([self = QPointer<MainWindow>(this)] {
        return self && self->m_torrentPanel && self->m_torrentPanel->engineRunning();
    });
#endif
#ifdef EMULE_HAVE_HOSTER_JD
    // hoster links of web search rows go to the Hoster tab while hoster downloads are on
    Ed2kLinkImporter::setHosterLinkHandler(
        [self = QPointer<MainWindow>(this)](const QList<QStringList>& files, const QString& package,
                                            QWidget*) {
            if (!self || !self->m_hosterPanel)
                return;
            self->switchToTab(TabHoster);
            self->m_hosterPanel->addLinks(files, package);
        },
        [self = QPointer<MainWindow>(this)] {
            return self && self->m_hosterPanel && self->m_hosterPanel->hostersEnabled();
        });
    // links window of a web row without Download: Options where hoster downloads go on
    Ed2kLinkImporter::setHosterSetupHandler([self = QPointer<MainWindow>(this)](QWidget*) {
        if (self)
            self->showOptionsDialog(thePrefs.ed3kEnabled() ? OptionsDialog::PageEd3kHoster
                                                           : OptionsDialog::PageEd3k);
    });
    // container search rows: the fetched .dlc opens in the Hoster tab
    Ed2kLinkImporter::setHosterContainerHandler(
        [self = QPointer<MainWindow>(this)](const QString& name, const QByteArray& containerData, QWidget*) {
            if (!self || !self->m_hosterPanel)
                return;
            self->switchToTab(TabHoster);
            self->m_hosterPanel->openContainerData(name, containerData);
        });
#endif

    // before the pages, so their lists bind to the skin colours right away
    if (const QString& profile = theUiState.skinProfilePath(); !profile.isEmpty())
        m_skinEngine.loadProfile(profile);
    SkinColors::instance().setColors(m_skinEngine.colors(), m_skinEngine.listImages());
    SkinIcons::instance().setFiles(m_skinEngine.iconFiles());
    setupPages();
    rebuildToolbar();
    setupStatusBar();

    // MFC CemuleDlg::PreTranslateMessage (EmuleDlg.cpp:3021): Ctrl+Tab cycles windows.
    // NextChild/PreviousChild carry each platform's binding (Ctrl+Tab everywhere).
    connect(new QShortcut(QKeySequence::NextChild, this), &QShortcut::activated,
            this, [this] { cycleTab(1); });
    connect(new QShortcut(QKeySequence::PreviousChild, this), &QShortcut::activated,
            this, [this] { cycleTab(-1); });

    // Anywhere in the GUI can now put a line in the status bar without knowing about
    // MainWindow — the Qt stand-in for MFC's LOG_STATUSBAR (srchybrid/EmuleDlg.cpp:897).
    StatusBarNotifier::setSink([self = QPointer<MainWindow>(this)](const QString& text, int ms) {
        if (!self)
            return;
        if (ms > 0) {
            self->statusBar()->showMessage(text, ms);
        } else {
            // A transient message paints over the permanent label, so drop it first —
            // otherwise this line would stay hidden for the rest of that timeout.
            self->statusBar()->clearMessage();
            self->setStatusMessage(text);
        }
    });

    switchToTab(TabKad);

    // Restore saved window size and position (default 900×620 if no saved state).
    theUiState.bindMainWindow(this);

    // System tray icon for popup notifications
    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        m_trayIcon = new QSystemTrayIcon(this);
        updateTrayIcon(/*force*/ true);
        updateTrayToolTip();   // before the first rate arrives a second from now
        m_trayIcon->setVisible(thePrefs.showTrayIcon());
        connect(m_trayIcon, &QSystemTrayIcon::activated,
                this, &MainWindow::onTrayIconClicked);
        connect(m_trayIcon, &QSystemTrayIcon::messageClicked, this, [this]() {
#ifdef Q_OS_MACOS
            // Old entries stay in Notification Center and Qt can't say which was clicked:
            // own action only for a fresh pop-up with no other one right before it
            if (m_notificationClick
                && (m_notificationOverlap || !m_notificationShownAt.isValid()
                    || m_notificationShownAt.elapsed() >= kFreshPopupMs))
                m_notificationClick = nullptr;
#endif
            logDebug(QStringLiteral("Pop-up clicked (%1)")
                         .arg(m_notificationClick ? QStringLiteral("own action") : QStringLiteral("restore")));
            if (m_notificationClick)
                m_notificationClick();
            else
                restoreWindow();
        });

        m_trayMenu = new TrayMenuManager(this);
        connect(m_trayMenu, &QMenu::aboutToShow, this, [this]() {
            m_trayMenu->updateState(m_ed2kConnected, m_kadRunning,
                                    m_ipc && m_ipc->isConnected());
            m_trayMenu->setAlwaysOnTopState(thePrefs.showExtControls() && !isWaylandPlatform(),
                                            alwaysOnTopEffective());
        });
        connect(m_trayMenu, &TrayMenuManager::alwaysOnTopToggled,
                this, &MainWindow::setAlwaysOnTop);
        connect(m_trayMenu, &TrayMenuManager::restoreRequested, this, [this]() {
            restoreWindow();
        });
        connect(m_trayMenu, &TrayMenuManager::connectRequested,
                this, &MainWindow::onConnectToggle);
        connect(m_trayMenu, &TrayMenuManager::disconnectRequested,
                this, &MainWindow::onConnectToggle);
        connect(m_trayMenu, &TrayMenuManager::optionsRequested,
                this, [this] { showOptionsFromOutside(); });
        connect(m_trayMenu, &QMenu::aboutToHide, this, &MainWindow::updateSpeedLimitTip);
        connect(m_trayMenu, &TrayMenuManager::exitRequested,
                this, &MainWindow::forceQuit);
#ifndef Q_OS_WIN
        // Linux: StatusNotifierItem hosts (XFCE, KDE, GNOME ext.) show the menu over
        // DBusMenu and may never send ContextMenu() for a popup of our own (issue #38)
        m_trayIcon->setContextMenu(m_trayMenu);
#endif

#ifdef Q_OS_WIN
        // The shell can miss or lose the icon (NIM_ADD before Explorer's tray is up, or
        // timed out) and Qt never retries: hidden in the tray there'd be no way back in
        auto* trayWatch = new QTimer(this);
        connect(trayWatch, &QTimer::timeout, this, [this] { (void)ensureTrayIconShown(); });
        trayWatch->start(15'000);
#endif
    }

    // Download progress on the taskbar button / Dock / launcher
    m_taskbarProgress = std::make_unique<TaskbarProgress>(
        TaskbarProgress::createPlatformBackend(this));
    m_taskbarProgress->setEnabled(theUiState.showTaskbarProgress());

#ifdef Q_OS_MAC
    // Ensure Cmd+Q always quits (bypasses minimize-to-tray)
    auto* quitAction = new QAction(tr("Quit eMule Qt"), this);
    quitAction->setMenuRole(QAction::QuitRole);
    connect(quitAction, &QAction::triggered, this, &MainWindow::forceQuit);
    menuBar()->addAction(quitAction);
#elif !defined(Q_OS_WIN)
    // Linux/BSD desktops: Ctrl+Q quits (issue #41). Windows keeps Alt+F4 only, like MFC
    auto* quitAction = new QAction(this);
    quitAction->setShortcut(QKeySequence::Quit);
    connect(quitAction, &QAction::triggered, this, &MainWindow::forceQuit);
    addAction(quitAction);
#endif

    // Clipboard monitoring — prompt user when ed2k file links are copied (MFC SearchClipboard)
    connect(QApplication::clipboard(), &QClipboard::dataChanged,
            this, &MainWindow::onClipboardChanged);

    // dataChanged alone is not enough. The Cocoa plugin emits it only when the application
    // *becomes* active and the pasteboard's change count has moved since its last sync, so a
    // link that was already on the pasteboard when eMule Qt started announces itself once at
    // best and often not at all. MFC has the same problem and solves it by polling once a
    // second (CUploadQueue::Process, srchybrid/UploadQueue.cpp:925); re-checking on activation
    // covers the same ground without reading the pasteboard while nothing is happening.
    //
    // Queued through the event loop deliberately: QCocoaClipboard connects to this very
    // signal when QApplication::clipboard() is first touched — the line just above — and it
    // is that handler which re-syncs the pasteboard. Reading it synchronously here could
    // hand us the stale cache instead.
    // Logout / shutdown / Dock Quit close the window too: those must quit, not hide
    connect(qApp, &QGuiApplication::commitDataRequest, this, [this] { m_quitRequested = true; });
    qApp->installEventFilter(this);   // QEvent::Quit, see eventFilter()

    connect(qApp, &QGuiApplication::applicationStateChanged, this,
            [this](Qt::ApplicationState state) {
        if (state == Qt::ApplicationActive)
            QTimer::singleShot(0, this, &MainWindow::onClipboardChanged);
    });

    // Version checker
    m_versionChecker = new VersionChecker(this);
    // its "ed3kNodes" list: the default first contact on the ed3k Kad page
    m_kadPanel->ed3kPanel()->setVersionChecker(m_versionChecker);
    connect(m_versionChecker, &VersionChecker::newVersionAvailable,
            this, [this](const VersionChecker::Manifest& info, bool manual) {
        // A core with --autoupdate installs it for this GUI too: only the menu item asks.
        // A remote core updates itself alone, so there we ask
        if (!manual && m_ipc && m_ipc->isConnected() && m_ipc->coreUpdatesThisGui()) {
            logInfo(QStringLiteral("eMule Qt %1 is out, the core auto-updates to it").arg(info.latest));
            return;
        }
        // The "core is newer" box is up and says the same
        if (!manual && m_coreNewerBox && m_ipc && info.latest == m_ipc->coreVersion()
            && !info.isBelowMinimum(QCoreApplication::applicationVersion()))
            return;
        // Announced for both the menu item and the interval check — a new release is
        // worth interrupting for either way.
        if (thePrefs.notifyOnNewVersion())
            showNotification(tr("New Version Available"),
                             tr("eMule Qt %1 has been released.").arg(info.latest));

        const QString released = info.date.isValid()
            ? tr("Version %1 of eMule Qt was released on %2.")
                  .arg(info.latest, toDisplayString(info.date, QLocale::LongFormat))
            : tr("Version %1 of eMule Qt is available.").arg(info.latest);

        // Optional manifest "description" + "changelog" bullets; both empty = old plain text
        QString head = released.toHtmlEscaped();
        if (!info.description.isEmpty())
            head += QStringLiteral("<p>%1</p>")
                        .arg(info.description.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>")));
        if (!info.changelog.isEmpty()) {
            head += QStringLiteral("<ul>");
            for (const QString& line : info.changelog)
                head += QStringLiteral("<li>%1</li>").arg(line.toHtmlEscaped());
            head += QStringLiteral("</ul>");
        }
        const QString current = QCoreApplication::applicationVersion();
        // Below manifest "minVersion": possible major bugs, no "No" - both buttons quit
        const bool required = info.isBelowMinimum(current);
        if (required && qEnvironmentVariableIntValue("EMULEQT_DOCKER_GUI") == 1) {
            // run.sh restarts a closed GUI with the same old version: warn, keep running
            const QString text = tr("%1\n\nYou are running %2, but at least %3 is required: this version may "
                                    "have major bugs. To update, pull the new Docker image and recreate the container.")
                                     .arg(head, current.toHtmlEscaped(), info.minVersion.toHtmlEscaped())
                                     .replace(QLatin1Char('\n'), QStringLiteral("<br>"));
            QMessageBox box(QMessageBox::Warning, tr("Update Required"), text, QMessageBox::Ok, this);
            box.setTextFormat(Qt::RichText);
            box.exec();
            return;
        }
        const QString body = (required
            ? tr("%1\n\nYou are running %2, but at least %3 is required: this version may "
                 "have major bugs. eMule Qt will exit now. Open the eMule Qt website?")
                  .arg(head, current.toHtmlEscaped(), info.minVersion.toHtmlEscaped())
            : tr("%1\n\nYou are running %2. Open the eMule Qt website?")
                  .arg(head, current.toHtmlEscaped()))
            .replace(QLatin1Char('\n'), QStringLiteral("<br>"));

        QMessageBox box(required ? QMessageBox::Warning : QMessageBox::Question,
                        required ? tr("Update Required") : tr("New Version Available"), body,
                        required ? QMessageBox::Yes : QMessageBox::Yes | QMessageBox::No, this);
        box.setTextFormat(Qt::RichText);
        if (required) {
            QPushButton* exitButton = box.addButton(tr("Exit"), QMessageBox::RejectRole);
            box.setEscapeButton(exitButton);
            box.setDefaultButton(QMessageBox::Yes);
        }
        box.exec();
        const bool yes = box.clickedButton() == box.button(QMessageBox::Yes);
        if (yes)
            QDesktopServices::openUrl(QUrl(QString(kWebsiteUrl)));
        if (required) {
            // Yes, Exit, Esc and the title-bar close all end up here
            logWarning(QStringLiteral("Exiting: eMule Qt %1 is below the required minimum %2")
                           .arg(current, info.minVersion));
            quitWithoutPrompt();
            close();
        }
    });
    connect(m_versionChecker, &VersionChecker::upToDate,
            this, [this](const QString& current, bool manual) {
        // The interval check stays silent — nobody asked it anything.
        if (manual)
            QMessageBox::information(
                this, tr("Version Check"),
                tr("You are running the latest version of eMule Qt (v%1).").arg(current));
    });
    connect(m_versionChecker, &VersionChecker::checkFailed,
            this, [this](const QString& reason, bool manual) {
        if (manual)
            QMessageBox::warning(
                this, tr("Version Check"),
                tr("Could not check for a new version:\n\n%1").arg(reason));
    });
    connect(m_versionChecker, &VersionChecker::checkCompleted,
            this, [](qint64 whenSecs) {
        // UiState, not thePrefs: the daemon owns preferences.yml and never runs a
        // check, so this is the only store the GUI can write (see UiState.h).
        theUiState.setLastVersionCheck(whenSecs);
    });

    // Installed manifest skins follow their published sha256
    m_skinInstaller = new SkinInstaller(this);
    connect(m_versionChecker, &VersionChecker::manifestReceived,
            this, [this](const VersionChecker::Manifest& info) {
        m_skinInstaller->updateInstalled(info.skins);
    });
    connect(m_skinInstaller, &SkinInstaller::finished,
            this, [this](const QString& id, bool ok, const QString&) { onSkinInstalled(id, ok); });
}

MainWindow::~MainWindow()
{
    StatusBarNotifier::setSink({});   // nothing left to post to
#ifdef Q_OS_WIN
    delete m_miniMule;   // parentless, see onTrayIconClicked()
#endif
}

void MainWindow::switchToTab(Tab tab)
{
    // single transfer mode: the network's jobs are in Transfers
    if (singleTransferHides(tab))
        tab = TabTransfers;
    // TabTorrents has no page without BitTorrent
    if (tab < 0 || tab >= m_pages->count() || isTabHidden(tab))
        return;
    m_pages->setCurrentIndex(tab);

    // Update the toolbar button to match
    for (auto* action : m_tabGroup->actions()) {
        if (action->data().toInt() == tab) {
            action->setChecked(true);
            break;
        }
    }
}

void MainWindow::applyFeatureTabs()
{
    if (m_tabGroup) {
        for (auto* action : m_tabGroup->actions())
            action->setVisible(!isTabHidden(action->data().toInt()));
    }
    if (isTabHidden(m_pages->currentIndex()))
        switchToTab(TabTransfers);
    // log tabs of a network follow its switch too
    if (m_serverPanel) {
        LogWidget* log = m_serverPanel->logWidget();
        log->setUsenetTabVisible(thePrefs.usenetEnabled() && thePrefs.showUsenetLog());
        log->setTorrentTabVisible(thePrefs.btEnabled(), thePrefs.btVerboseLog());
        log->setHosterTabVisible(thePrefs.hosterDownloadsOn(), thePrefs.hosterVerboseLog());
        log->setEd3kTabsVisible(thePrefs.ed3kEnabled(), thePrefs.ed3kVerboseLog());
    }
    // the hoster proxy's store node follows the hoster switch
    if (m_sharedFilesPanel)
        m_sharedFilesPanel->setProxyCacheVisible(thePrefs.hosterDownloadsOn());
    // "Show all downloads" only while a network has a window of its own
    if (m_transferPanel)
        m_transferPanel->updateAllNetworksCheck();

    m_torrentsShown = !isTabHidden(TabTorrents);
    m_hosterShown = !isTabHidden(TabHoster);
    m_usenetShown = !isTabHidden(TabUsenet);
    updateConnectButton();   // names the enabled networks
}

void MainWindow::applyFeatureSwitches()
{
    // a feature switched on brings its button back, even one removed from a customized toolbar
    bool toolbarChanged = false;
    if (!m_torrentsShown && !isTabHidden(TabTorrents))
        toolbarChanged |= restoreToolbarButton(ToolbarButtonId::Torrents);
    if (!m_hosterShown && !isTabHidden(TabHoster))
        toolbarChanged |= restoreToolbarButton(ToolbarButtonId::Hoster);
    if (!m_usenetShown && !isTabHidden(TabUsenet))
        toolbarChanged |= restoreToolbarButton(ToolbarButtonId::Usenet);

    m_serverPanel->logWidget()->setLeecherTabVisible(thePrefs.antiLeecher() || thePrefs.clientAnalyzer());
    m_searchPanel->setEd3kMethodVisible(thePrefs.ed3kEnabled());
    m_searchPanel->setTorrentSearchVisible(thePrefs.btEnabled());
    if (toolbarChanged)
        rebuildToolbar();   // applies the tabs too
    else
        applyFeatureTabs();
}

void MainWindow::onToolbarAction(QAction* action)
{
    const int idx = action->data().toInt();
    if (idx >= 0 && idx < m_pages->count())
        m_pages->setCurrentIndex(idx);
}

void MainWindow::onConnectToggle()
{
    toggleNetworks(true);
}

void MainWindow::toggleNetworks(bool torrents)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // MFC OnBnClickedConnect: Cancel and Disconnect both close the connection
    if (connectButtonState() != ConnectButtonState::Connect) {
        // Disconnect only what is connected or connecting
        if (m_ed2kConnected || m_ed2kConnecting) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::DisconnectFromServer);
            m_ipc->sendRequest(std::move(req));
        }
        if (m_kadRunning) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::DisconnectKad);
            m_ipc->sendRequest(std::move(req));
        }
        if (m_ed3kRunning) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::SetEd3kConnected);
            req.append(false);
            m_ipc->sendRequest(std::move(req));
        }
        // torrents go on, without DHT and trackers
        if (torrents && thePrefs.btEnabled()) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::SetBtConnected);
            req.append(false);
            m_ipc->sendRequest(std::move(req));
        }
    } else {
        if (torrents) {
            Ipc::IpcMessage reqBt(Ipc::IpcMsgType::SetBtConnected);
            reqBt.append(true);
            m_ipc->sendRequest(std::move(reqBt));
        }

        // The toolbar Connect brings up the networks the user has enabled (its
        // "auto" set). If both are disabled there is nothing to connect — surface
        // a popup instead of a silent no-op. (Explicit per-server connects go
        // through other paths and are not gated by these prefs.)
        // "Disable eD2K" covers Kad too: the core refuses both
        const bool ed2kEnabled = thePrefs.networkED2K() && !thePrefs.disableEd2k();
        const bool kadEnabled  = thePrefs.kadEnabled() && !thePrefs.disableEd2k();
        const bool ed3kEnabled = thePrefs.ed3kEnabled();

        if (ed3kEnabled) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::SetEd3kConnected);
            req.append(true);
            m_ipc->sendRequest(std::move(req));
        }
        if (!ed2kEnabled && !kadEnabled) {
            if (ed3kEnabled)
                return;
            QMessageBox::warning(this, tr("Cannot Connect"),
                tr("Both the eD2K and Kad networks are disabled.\n\n"
                   "Enable at least one under Options → Connection to connect."));
            return;
        }

        if (ed2kEnabled) {
            Ipc::IpcMessage reqEd2k(Ipc::IpcMsgType::ConnectToServer);
            m_ipc->sendRequest(std::move(reqEd2k));
        }
        if (kadEnabled) {
            Ipc::IpcMessage reqKad(Ipc::IpcMsgType::BootstrapKad);
            m_ipc->sendRequest(std::move(reqKad));
        }
    }
}

void MainWindow::setIpcClient(IpcClient* ipc)
{
    m_ipc = ipc;
    if (m_trayMenu)
        m_trayMenu->setIpcClient(ipc);
    if (m_speedPopup)
        m_speedPopup->setIpcClient(ipc);

    // A link sitting in the clipboard at startup reaches onClipboardChanged() before there
    // is a daemon to import it into, and that check leaves such text unrecorded on purpose.
    // This is what comes back for it. Fires again on every reconnect, which costs nothing:
    // unchanged clipboard text short-circuits on m_lastClipboardContents.
    if (ipc)
        connect(ipc, &IpcClient::connected, this, &MainWindow::onClipboardChanged,
                Qt::UniqueConnection);

    // First start (or first start after an upgrade): the wizard reads the daemon's
    // settings, so it waits for the handshake like everything else that needs them.
    if (ipc)
        connect(ipc, &IpcClient::connected, this, &MainWindow::maybeShowFirstStartWizard,
                Qt::UniqueConnection);

    // "View Shared Files" answer: the peer's list is a Search tab (MFC), and we go there.
    if (ipc)
        connect(ipc, &IpcClient::clientSharedFilesReceived, this,
                &MainWindow::onClientSharedFilesReceived, Qt::UniqueConnection);

    // network switches are the core's: the GUI copy lands after Options closed
    if (ipc)
        connect(ipc, &IpcClient::preferencesMirrored, this, &MainWindow::applyFeatureSwitches,
                Qt::UniqueConnection);

    // Title names a core of another version
    if (ipc) {
        connect(ipc, &IpcClient::connected, this, &MainWindow::updateWindowTitle, Qt::UniqueConnection);
        connect(ipc, &IpcClient::disconnected, this, &MainWindow::updateWindowTitle, Qt::UniqueConnection);
    }

    // ed3k node label: asked once per connection, then pushed
    if (ipc) {
        connect(ipc, &IpcClient::connected, this, &MainWindow::requestEd3kStatus, Qt::UniqueConnection);
        connect(ipc, &IpcClient::connected, this, &MainWindow::loadCoreWebServices, Qt::UniqueConnection);
        connect(ipc, &IpcClient::disconnected, this, [this] { setEd3kStatus({}); });
        connect(ipc, &IpcClient::ed3kStatusChanged, this,
                [this](const Ipc::IpcMessage& msg) { setEd3kStatus(msg.fieldMap(0)); });
        // the HighSpeed Credits counters alone (at most 1/s)
        connect(ipc, &IpcClient::ed3kCreditsChanged, this, [this](const Ipc::IpcMessage& msg) {
            const QCborMap counters = msg.fieldMap(0);
            if (m_transferPanel)
                m_transferPanel->setCreditCounters(counters);
            if (m_hosterPanel)
                m_hosterPanel->setCreditCounters(counters);
        });
        // a new connection: told again at once
        connect(ipc, &IpcClient::connected, this, [this] { m_creditsWatchSent.invalidate(); });
        if (!m_creditsWatch) {
            m_creditsWatch = new QTimer(this);
            m_creditsWatch->setInterval(5000);
            connect(m_creditsWatch, &QTimer::timeout, this, &MainWindow::checkCreditsWatch);
            m_creditsWatch->start();
        }
        if (ipc->isConnected())
            requestEd3kStatus();
    }

    // Where the link to the core stands, in the status bar: an empty window with
    // no word on why is indistinguishable from a hang.
    if (ipc) {
        connect(ipc, &IpcClient::coreLinkChanged, this, &MainWindow::onCoreLinkChanged,
                Qt::UniqueConnection);
        connect(ipc, &IpcClient::dispatchBlocked, this, &MainWindow::raiseBlockingDialog,
                Qt::UniqueConnection);
        onCoreLinkChanged();
    }
}

void MainWindow::showOptionsDialog(int page)
{
    // tray or MiniMule while Options is open: that one, not a second
    if (auto* open = findChild<OptionsDialog*>(Qt::FindDirectChildrenOnly)) {
        if (page >= 0 && page < OptionsDialog::PageCount)
            open->selectPage(page);
        activateApp();
        open->raise();
        open->activateWindow();
        return;
    }
    OptionsDialog dlg(m_ipc, m_statsPanel, this);
    if (page >= 0 && page < OptionsDialog::PageCount)
        dlg.selectPage(page);
    connect(&dlg, &OptionsDialog::changeSkinRequested, this, &MainWindow::openSkinBrowser);
    connect(&dlg, &OptionsDialog::testNotificationRequested, this, [this](const QString& soundFile) {
        // MFC IDS_MAIN_READY
        showNotification(QStringLiteral("eMule Qt"),
                         tr("eMule Version %1 ready").arg(QCoreApplication::applicationVersion()),
                         soundFile);
    });
    QString showFeed;   // "Show Feed" closed the dialog
    connect(&dlg, &OptionsDialog::showFeedRequested, this, [&showFeed](const QString& name) { showFeed = name; });
    const bool hadSpeedGraph = (m_speedGraph != nullptr);
    const bool hadDwlPercentage = thePrefs.showDwlPercentage();
    const int hadBarMode = thePrefs.downloadBarMode();
    const bool hadSimpleUploadBar = thePrefs.simpleUploadBar();
    const bool hadNetworkNames = thePrefs.showNetworkNames();
    const bool hadActiveBold = thePrefs.showActiveDownloadsBold();
    const int hadDepth3D = thePrefs.depth3D();
    const int hadDateFormat = theUiState.dateFormat();

    dlg.exec();
    updateSpeedLimitTip();
    applyTrayIconVisibility();
    applyToolbarBadges();
    m_ircPanel->applyChatPrefs();

    // Progress bars and date columns read the prefs at paint; paused rows get no push to repaint them
    if (thePrefs.showDwlPercentage() != hadDwlPercentage
        || thePrefs.downloadBarMode() != hadBarMode
        || thePrefs.simpleUploadBar() != hadSimpleUploadBar
        || thePrefs.showNetworkNames() != hadNetworkNames
        || thePrefs.showActiveDownloadsBold() != hadActiveBold
        || thePrefs.depth3D() != hadDepth3D
        || theUiState.dateFormat() != hadDateFormat)
        update();

    // Rebuild toolbar if speed graph visibility changed
    applyToolbarKeyTips();   // extended controls may have changed
    if (thePrefs.showSpeedGraph() != hadSpeedGraph)
        rebuildToolbar();
    else if (m_speedGraph)
        m_speedGraph->setTimeRangeMinutes(
            static_cast<int>(thePrefs.speedGraphTimeRangeMin()));

    // Options the panels act on by themselves
    m_transferPanel->applyDisplayOptions();
    m_messagesPanel->applyDisplayOptions();
    if (m_usenetPanel)
        m_usenetPanel->applyDisplayOptions();
    m_sharedFilesPanel->applyDisplayOptions();
    m_serverPanel->applyDisplayOptions();
    m_searchPanel->applyDisplayOptions();
#ifdef EMULE_HAVE_BITTORRENT
    if (m_torrentPanel)
        m_torrentPanel->applyDisplayOptions();
#endif
#ifdef EMULE_HAVE_HOSTER_JD
    if (m_hosterPanel)
        m_hosterPanel->applyDisplayOptions();
    updateClickNLoad();
#endif
    m_sharedFilesPanel->refreshSharedDirs();   // Directories page edits the share
    applyAlwaysOnTop();   // ext controls switched off: the pin goes with its menu entry
    updateWindowTitle();

    m_serverPanel->logWidget()->setIpcTabVisible(thePrefs.enableIpcLog());
    applyFeatureSwitches();   // again on preferencesMirrored: the core's values land later
    m_serverPanel->refreshUpdateUrl();   // Options "List..." edits the same URL
    updateFreeSpaceLabel();
    updateSessionTotalsLabel();

    // The daemon reacts to logToDiskCore over IPC; logToDiskGui is ours to act on.
    LogWidget::applyLogFileSettings();

    if (!showFeed.isEmpty()) {
        switchToTab(TabSearch);
        m_searchPanel->showIndexerFeed(showFeed);
    }

    m_taskbarProgress->setEnabled(theUiState.showTaskbarProgress());

    // Re-apply custom font if changed
    if (!thePrefs.logFont().isEmpty()) {
        QFont f;
        f.fromString(thePrefs.logFont());
        m_serverPanel->logWidget()->setCustomFont(f);
        m_messagesPanel->setCustomFont(f);
        m_ircPanel->setCustomFont(f);
    }
}

void MainWindow::onOptionsClicked()
{
    showOptionsDialog();
}

void MainWindow::showOptionsFromOutside(int page)
{
    // Deferred: from inside a tray menu's triggered() the menu still owns the input
    QMetaObject::invokeMethod(this, [this, page] {
        restoreWindow();
        activateApp();
        showOptionsDialog(page);
    }, Qt::QueuedConnection);
}

void MainWindow::updateSpeedLimitTip()
{
    if (!m_statusSpeed)
        return;
    const auto text = [](uint32 kb) {
        return kb == 0 ? tr("Unlimited") : tr("%1 KB/s").arg(kb);
    };
    m_statusSpeed->setToolTip(tr("Download limit: %1\nUpload limit: %2\nDouble-click to change")
                                  .arg(text(thePrefs.configuredMaxDownload()),
                                       text(thePrefs.configuredMaxUpload())));
}

void MainWindow::setEd2kStatus(bool connected, bool connecting, bool firewalled,
                               bool lowID)
{
    m_ed2kConnected = connected;
    m_ed2kConnecting = connecting && !connected;
    m_ed2kFirewalled = firewalled;
    m_ed2kLowID = lowID;
    updateNetworkStatsLabel();

    // Pane shows the full state where it fits, else the network name; colour carries the state
    QString state;
    if (connected) {
        // Orange for LowID, green for HighID — same convention as setKadStatus().
        state = lowID
            ? tr("eD2K: Connected (LowID)")
            : tr("eD2K: Connected");
        setStatusRole(m_statusEd2k, static_cast<int>(lowID ? TextRole::Caution : TextRole::Good));
        m_connStatus->setEd2kState(lowID
            ? ConnectionStatusWidget::Firewalled
            : ConnectionStatusWidget::Connected);
    } else if (connecting) {
        state = tr("eD2K: Connecting...");
        setStatusRole(m_statusEd2k, static_cast<int>(TextRole::Caution));
        m_connStatus->setEd2kState(ConnectionStatusWidget::Firewalled);
    } else if (m_netBlocked) {
        state = tr("Blocked: network interface not available");
        setStatusRole(m_statusEd2k, static_cast<int>(TextRole::Error));
        m_connStatus->setEd2kState(ConnectionStatusWidget::Disconnected);
    } else if (m_connOffline) {
        state = tr("eD2K: Offline (no internet connection)");
        setStatusRole(m_statusEd2k, static_cast<int>(TextRole::Error));
        m_connStatus->setEd2kState(ConnectionStatusWidget::Disconnected);
    } else {
        state = tr("eD2K: Disconnected");
        setStatusRole(m_statusEd2k, -1);
        m_connStatus->setEd2kState(ConnectionStatusWidget::Disconnected);
    }
    m_ed2kPaneText = state;
    updateNetworkPaneTexts();
    // MFC CMuleStatusBarCtrl::GetPaneToolTipText (MuleStatusBarCtrl.cpp:86-105)
    QString tip = m_netBlocked ? m_netBlockReason : QString();
    if (tip.isEmpty() && m_connOffline && !connected && !connecting)
        tip = m_connOfflineReason;
    if (tip.isEmpty() && connected && !m_ed2kServerName.isEmpty()) {
        tip = tr("eD2K Server: %1  (%2 Users)")
                  .arg(m_ed2kServerName, QLocale().toString(m_ed2kServerUsers));
    }
    m_statusEd2k->setToolTip(tip.isEmpty() ? state : state + QLatin1Char('\n') + tip);
    if constexpr (VpnPromo::kEnabled) {
        const auto pitch = lowID ? VpnPromo::Pitch::HighId : VpnPromo::Pitch::Anonymity;
        if (m_statusVpn) {
            m_statusVpn->setText(VpnPromo::Text::statusHtml(pitch));
            m_statusVpn->setToolTip(VpnPromo::Text::html(pitch) + QStringLiteral("<br>") + VpnPromo::Text::toolTip());
            m_statusVpn->setVisible(connected);
        }
        // once per session, Server Info linkifies the URL
        if (connected && !m_vpnLogShown && m_serverPanel && m_serverPanel->logWidget()) {
            m_vpnLogShown = true;
            m_serverPanel->logWidget()->appendServerInfo(VpnPromo::Text::plain(pitch));
        }
    }
    updateConnectButton();
    scheduleLowIdHint();
}

void MainWindow::setEd2kServer(const QString& name, qint64 users)
{
    m_ed2kServerName = name;
    m_ed2kServerUsers = users;
}

void MainWindow::setUssStatus(bool enabled, int state, qint64 limitBytes, qint64 latencyMs,
                              qint64 lowestMs, bool msTolerance)
{
    m_statusUss->setVisible(enabled);
    if (!enabled)
        return;
    // MFC CemuleDlg::ShowPing (EmuleDlg.cpp:1156-1169): limit | ping [| % of the lowest]
    // The states are MFC's IDS_USS_STATE_* texts; while it steers, the figures show.
    QString text = tr("Preparing...");
    if (state == 2)
        text = tr("Waiting...");
    else if (state == 3)
        text = tr("Error!");
    if (state == 4) {
        const QString limit = QString::number(static_cast<double>(limitBytes) / 1024.0, 'f', 1);
        text = lowestMs > 0 && !msTolerance
            ? QStringLiteral("%1 | %2ms | %3%").arg(limit).arg(latencyMs).arg(latencyMs * 100 / lowestMs)
            : QStringLiteral("%1 | %2ms").arg(limit).arg(latencyMs);
    }
    m_statusUss->setText(text);
}

void MainWindow::setNetworkBlocked(bool blocked, const QString& reason)
{
    // the core logs the block once; repeat it here so a GUI attached later sees it too
    if (blocked && (!m_netBlocked || reason != m_netBlockReason))
        StatusBarNotifier::post(tr("Network interface: %1 — no connection is opened until it "
                                   "is available").arg(reason));
    m_netBlocked = blocked;
    m_netBlockReason = reason;
    updateBindScope();
}

void MainWindow::updateBindScope()
{
    using namespace BindAddress;
    const QString selector = thePrefs.bindAddress().trimmed();
    // a container's core is on loopback, yet its interface is not here: it is up, we do not see it
    const bool foreign = !selector.isEmpty() && m_ipc
        && (!m_ipc->isLocalConnection()
            || (!m_netBlocked && resolve(selector, localInterfaces()).state == State::Blocked));
    setForeign(foreign);
}

void MainWindow::setConnectionOffline(bool offline, const QString& reason)
{
    m_connOffline = offline;
    m_connOfflineReason = reason;
}

void MainWindow::setKadStatus(bool running, bool kadConnected, bool firewalled,
                              bool firewalledVerified, bool buddyMissing)
{
    m_kadRunning = running;
    m_kadConnected = kadConnected;
    m_kadFirewalled = firewalled;
    m_kadFirewalledVerified = firewalledVerified;
    updateNetworkStatsLabel();
    if (m_transferPanel)
        m_transferPanel->setKadStatus(running, kadConnected);

    // Pane shows the full state where it fits, else the network name; colour carries the state
    QString tip;
    if (kadConnected && !firewalled) {
        m_kadPaneText = tr("Kad: Connected");
        setStatusRole(m_statusKad, static_cast<int>(TextRole::Good));
        m_connStatus->setKadState(ConnectionStatusWidget::Connected);
    } else if (kadConnected && buddyMissing) {
        m_kadPaneText = tr("Kad: Connected (Firewalled, no buddy)");
        tip = tr("No Kad buddy found yet: other firewalled clients cannot reach you through Kad");
        setStatusRole(m_statusKad, static_cast<int>(TextRole::Info));
        m_connStatus->setKadState(ConnectionStatusWidget::NoBuddy);
    } else if (kadConnected && firewalled) {
        m_kadPaneText = tr("Kad: Connected (Firewalled)");
        setStatusRole(m_statusKad, static_cast<int>(TextRole::Caution));
        m_connStatus->setKadState(ConnectionStatusWidget::Firewalled);
    } else if (running) {
        m_kadPaneText = tr("Kad: Connecting...");
        setStatusRole(m_statusKad, static_cast<int>(TextRole::Caution));
        m_connStatus->setKadState(ConnectionStatusWidget::Firewalled);
    } else {
        m_kadPaneText = tr("Kad: Disconnected");
        setStatusRole(m_statusKad, -1);
        m_connStatus->setKadState(ConnectionStatusWidget::Disconnected);
    }
    m_statusKad->setToolTip(tip.isEmpty() ? m_kadPaneText : m_kadPaneText + QLatin1Char('\n') + tip);
    updateNetworkPaneTexts();
    updateConnectButton();
    scheduleLowIdHint();
}

void MainWindow::noteEd2kPorts(const QCborMap& info, bool open)
{
    const int tcp = int(info.value(QStringLiteral("listenTcpPort")).toInteger());
    if (tcp != 0)
        notePorts(UiState::PortNetwork::Ed2k, tcp, int(info.value(QStringLiteral("listenUdpPort")).toInteger()), open);
}

void MainWindow::setEd3kStatus(const QCborMap& status)
{
    // the "Move to ... ed3k Key" entries follow the node and its anonymous key
    const Ed3kKeyState keyState{status.value(QStringLiteral("running")).toBool(),
                                status.value(QStringLiteral("hide")).toMap().value(QStringLiteral("running")).toBool()};
    if (m_transferPanel)
        m_transferPanel->setEd3kKeyState(keyState);
    const QCborMap credit = status.value(QStringLiteral("credit")).toMap();
    if (m_transferPanel)
        m_transferPanel->setCreditStatus(credit);
    if (m_hosterPanel)
        m_hosterPanel->setCreditStatus(credit);
    if (m_sharedFilesPanel)
        m_sharedFilesPanel->setEd3kKeyState(keyState);
    const bool running = status.value(QStringLiteral("running")).toBool();
    // const bool connected = running && status.value(QStringLiteral("contacts")).toInteger() > 0;
    // connected once node lookups got enough answers (as eMule Kad publishes), not at 1 contact
    const bool connected = running && status.value(QStringLiteral("kadConnected")).toBool();
    if (running != m_ed3kRunning || connected != m_ed3kConnected) {
        m_ed3kRunning = running;
        m_ed3kConnected = connected;
        updateConnectButton();
    }
    watchEd3kPort(status);
    if (!m_statusEd3k)
        return;
    if (!running) {
        m_statusEd3k->hide();
        m_statusEd3kIcon->hide();
        return;
    }
    const qint64 contacts = status.value(QStringLiteral("contacts")).toInteger();
    const qint64 class4 = status.value(QStringLiteral("class4")).toInteger();
    const qint64 class6 = status.value(QStringLiteral("class6")).toInteger();
    const bool router = status.value(QStringLiteral("router")).toBool();
    const bool firewalled = NetworkInfoDialog::ed3kFirewalled(status);
    // Pane shows the full state where it fits, else the network name; colour carries the state
    QString state;
    // if (contacts > 0 && !firewalled) {
    if (connected && !firewalled) {
        state = tr("ed3k: Connected");
        setStatusRole(m_statusEd3k, static_cast<int>(TextRole::Good));
        m_statusEd3kIcon->setState(ConnectionStatusWidget::Connected);
    // } else if (contacts > 0) {
    } else if (connected) {
        state = tr("ed3k: Connected (Firewalled)");
        setStatusRole(m_statusEd3k, static_cast<int>(TextRole::Caution));
        m_statusEd3kIcon->setState(ConnectionStatusWidget::Firewalled);
    } else {
        // like Kad: connecting shows orange (as firewalled), too few answers yet
        state = tr("ed3k: Connecting...");
        setStatusRole(m_statusEd3k, static_cast<int>(TextRole::Caution));
        // m_statusEd3kIcon->setState(ConnectionStatusWidget::Disconnected);
        m_statusEd3kIcon->setState(ConnectionStatusWidget::Firewalled);
    }
    const auto className = [](qint64 c) {
        switch (c) {
        case 1: return tr("open");
        case 2: return tr("cone NAT");
        case 3: return tr("symmetric NAT");
        default: return tr("unknown");
        }
    };
    const QString nodeId = status.value(QStringLiteral("nodeId")).toString();
    // was: m_statusEd3k->setToolTip(tr("ed3k node %1\nUDP port: ...").arg(...));
    QString tip = state + QLatin1Char('\n') + tr("ed3k node %1\nUDP port: %2\nContacts: %3\nIPv4: %4\nIPv6: %5\nRouter: %6")
                      .arg(argStr(nodeId.left(8).toUpper()),
                           argStr(status.value(QStringLiteral("udpPort")).toInteger()),
                           argStr(contacts),
                           argStr(className(class4)), argStr(className(class6)), argStr(router ? tr("yes") : tr("no")));
    // firewalled by class only: no ed3k node probed the port (tiny network), vs. a probe failed
    const qint64 untested = status.value(QStringLiteral("natUntested")).toInteger();
    if (firewalled)
        tip += QLatin1Char('\n') + (untested != 0
            ? tr("Not proven open: no ed3k node could test the port yet")
            : tr("Port test failed: a probe did not get through"));
    // batch 15: Kad's own network down (Protocol.md §10), bit 0 IPv4, bit 1 IPv6
    const qint64 kadOffline = status.value(QStringLiteral("kadOffline")).toInteger();
    if (kadOffline != 0) {
        QStringList families;
        if (kadOffline & 1)
            families << QStringLiteral("IPv4");
        if (kadOffline & 2)
            families << QStringLiteral("IPv6");
        tip += QLatin1Char('\n') + tr("Kad offline (%1)").arg(families.join(QLatin1Char('/')));
    }
    // hiding (hops.md §1)
    const QCborMap hide = status.value(QStringLiteral("hide")).toMap();
    if (hide.value(QStringLiteral("running")).toBool())
        tip += QLatin1Char('\n') + tr("hidden (%1/%2 paths)")
                                       .arg(argStr(hide.value(QStringLiteral("built")).toInteger()),
                                            argStr(hide.value(QStringLiteral("paths")).toInteger()));
    m_ed3kPaneText = state;
    updateNetworkPaneTexts();
    m_statusEd3k->setToolTip(tip);
    m_statusEd3kIcon->setToolTip(tip);
    m_statusEd3kIcon->show();
    m_statusEd3k->show();
}

void MainWindow::setNetworkStats(quint32 ed2kUsers, quint32 ed2kFiles,
                                 quint32 kadUsers, quint32 kadFiles)
{
    m_ed2kUsers = ed2kUsers;
    m_ed2kFiles = ed2kFiles;
    m_kadUsers = kadUsers;
    m_kadFiles = kadFiles;
    updateNetworkStatsLabel();
}

void MainWindow::setStatusMessage(const QString& text)
{
    if (!m_statusMsg)
        return;
    m_statusMsg->setText(text);
    m_statusMsg->show();
    if (const int secs = thePrefs.statusMessageSecs(); secs > 0)
        m_statusMsgExpiry->start(std::chrono::seconds(secs));
    else
        m_statusMsgExpiry->stop();
}

void MainWindow::setStreamToken(const QString& token)
{
    m_streamToken = token;

    // The panels each build their own URLs from it; the window needs its own copy
    // for the Downloads Folder button, which belongs to no panel.
    if (m_transferPanel)    m_transferPanel->setStreamToken(token);
    if (m_searchPanel)      m_searchPanel->setStreamToken(token);
    if (m_sharedFilesPanel) m_sharedFilesPanel->setStreamToken(token);
    if (m_usenetPanel)      m_usenetPanel->setStreamToken(token);
#ifdef EMULE_HAVE_BITTORRENT
    if (m_torrentPanel)     m_torrentPanel->setStreamToken(token);
#endif
#ifdef EMULE_HAVE_HOSTER_JD
    if (m_hosterPanel)      m_hosterPanel->setStreamToken(token);
#endif
}

void MainWindow::updateTransferRates(double upKBs, double downKBs,
                                     double upOH, double downOH)
{
    m_cachedUpKBs = upKBs;
    m_cachedDownKBs = downKBs;

    // Same unit + decimals as the lists: KB/s, MB/s past 1000 KB/s
    const auto rate = [](double kbs) { return formatByteRate(kbs * 1024.0); };
    if (thePrefs.showOverhead()) {
        m_statusUpLabel->setText(tr("Up: %1 (%2)").arg(rate(upKBs), rate(upOH)));
        m_statusDownLabel->setText(tr("Down: %1 (%2)").arg(rate(downKBs), rate(downOH)));
    } else {
        m_statusUpLabel->setText(tr("Up: %1").arg(rate(upKBs)));
        m_statusDownLabel->setText(tr("Down: %1").arg(rate(downKBs)));
    }
    updateTransferStateIcon(upKBs > 0.0, downKBs > 0.0);

    updateWindowTitle();

    // The graph is not fed from here: its samples come from the daemon's
    // StatsHistory via pollSpeedHistory(), so they survive a GUI restart and read
    // the same for every GUI attached to this core.

    // The tray meter is, though — this is our CemuleDlg::ShowTransferRate
    // (srchybrid/EmuleDlg.cpp:1120-1145), which draws the bar and retitles the tooltip
    // from the same rates.
    updateTrayIcon();
    updateTrayToolTip();
}

void MainWindow::setSessionTotals(const QCborMap& totals)
{
    if (totals == m_sessionTotals)
        return;
    m_sessionTotals = totals;
    updateSessionTotalsLabel();
}

void MainWindow::updateWindowTitle()
{
    // MFC ShowTransferRate (srchybrid/EmuleDlg.cpp:1147-1151). Unlike MFC the plain
    // title comes back when the option is switched off.
    const QString guiVersion = QApplication::applicationVersion();
    QString plainTitle = tr("eMule Qt v%1").arg(guiVersion);
    // Core of another version, e.g. a remote one; empty from a core before 0.7.21
    const QString coreVersion = m_ipc && m_ipc->isConnected() ? m_ipc->coreVersion() : QString();
    if (!coreVersion.isEmpty() && coreVersion != guiVersion)
        plainTitle += QStringLiteral(" [%1]").arg(tr("Core v%1").arg(coreVersion));
    if (thePrefs.showRatesInTitle()) {
        if (isVisible())
            setWindowTitle(QStringLiteral("(U:%1 D:%2) %3")
                               .arg(formatByteRate(m_cachedUpKBs * 1024.0),
                                    formatByteRate(m_cachedDownKBs * 1024.0), plainTitle));
    } else if (windowTitle() != plainTitle) {
        setWindowTitle(plainTitle);
    }
}

void MainWindow::updateTrayToolTip()
{
    if (!m_trayIcon)
        return;

    const QString state = (m_ed2kConnected || m_kadConnected)
        ? tr("Connected") : tr("Disconnected");
    const QString text = tr("eMule Qt v%1 (%2)\nUp: %3 | Down: %4")
        .arg(QApplication::applicationVersion(), state)
        .arg(formatByteRate(m_cachedUpKBs * 1024.0),
             formatByteRate(m_cachedDownKBs * 1024.0));

    // Same reason as the icon: on Linux this is a DBus property write, once a second.
    if (text == m_trayToolTip)
        return;
    m_trayToolTip = text;
    m_trayIcon->setToolTip(text);
}

void MainWindow::showNotification(const QString& title, const QString& message)
{
    showNotification(title, message,
                     thePrefs.notifySoundType() == 1 ? thePrefs.notifySoundFile() : QString());
}

void MainWindow::showNotification(const QString& title, const QString& message,
                                  std::function<void()> onClick)
{
    showNotification(title, message);
    m_notificationClick = std::move(onClick);
}

void MainWindow::showNotification(const QString& title, const QString& message,
                                  const QString& soundFile)
{
    m_notificationClick = nullptr;
    // System tray popup: Windows drops the balloon if the shell lost our icon
    // (NIM_ADD before Explorer's tray was up), so re-add it first
    if (trayInUse() && QSystemTrayIcon::supportsMessages()) {
        if (ensureTrayIconShown()) {
            // two pop-ups close together: a click may be on either, so no own action
            m_notificationOverlap = m_notificationShownAt.isValid()
                && m_notificationShownAt.elapsed() < kFreshPopupMs;
            m_notificationShownAt.start();
            m_trayIcon->showMessage(title, message, QSystemTrayIcon::Information, kPopupMs);
        } else if (!m_popupDropLogged) {
            m_popupDropLogged = true;
            logWarning(QStringLiteral("Pop-up not shown: tray icon not in the notification area"));
        }
    }
    m_lastNotification = {title, message, soundFile};

    if (!soundFile.isEmpty() && QFile::exists(soundFile)) {
        if (!m_notifySound)
            m_notifySound = new QSoundEffect(this);
        m_notifySound->setSource(QUrl::fromLocalFile(soundFile));
        m_notifySound->play();
    }
}

void MainWindow::dragEnterEvent(QDragEnterEvent* event)
{
    if (!isOurDrop(event->mimeData()))
        return;
    event->acceptProposedAction();
}

void MainWindow::dragMoveEvent(QDragMoveEvent* event)
{
    if (!isOurDrop(event->mimeData()))
        return;
    event->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent* event)
{
    // ed3k folders: the add dialog, as for a .torrent
    if (const QStringList folders = gui::ed3kFolderDropFiles(event->mimeData()); thePrefs.ed3kEnabled() && !folders.isEmpty()) {
        event->acceptProposedAction();
        // not modal inside the drop: the drag source waits for it
        QTimer::singleShot(0, this, [this, folders] {
            for (const QString& path : folders)
                AddEd3kFolderDialog::openFile(ed3kFolderContext(), path);
        });
        return;
    }
    if (const QStringList collections = gui::collectionDropFiles(event->mimeData()); !collections.isEmpty()) {
        event->acceptProposedAction();
        QTimer::singleShot(0, this, [this, collections] {
            for (const QString& path : collections)
                emit fileDropped(path);
        });
        return;
    }
    if (QStringList links = droppedLinks(event->mimeData()); !links.isEmpty()) {
        event->acceptProposedAction();
        // eD2K links in one go: one question for the lot
        QStringList ed2k;
        links.removeIf([&ed2k](const QString& link) {
            const bool isEd2k = link.startsWith(QStringLiteral("ed2k:"), Qt::CaseInsensitive);
            if (isEd2k)
                ed2k << link;
            return isEd2k;
        });
        if (!ed2k.isEmpty())
            links.prepend(ed2k.join(QLatin1Char('\n')));
        // not modal inside the drop: the drag source waits for it
        QTimer::singleShot(0, this, [this, links] {
            for (const QString& link : links)
                emit linkDropped(link);
        });
        return;
    }
#ifdef EMULE_HAVE_HOSTER_JD
    // Hoster downloads off: the drop is taken, and the prompt names the switch
    if (m_hosterPanel && !gui::containerDropFiles(event->mimeData()).isEmpty() && !thePrefs.hosterDownloadsOn()) {
        event->acceptProposedAction();
        // not modal inside the drop: the drag source waits for it
        QTimer::singleShot(0, this, [this] { std::ignore = requireHoster(); });
        return;
    }
    if (m_hosterPanel && !isTabHidden(TabHoster) && m_hosterPanel->acceptContainerDrop(event->mimeData())) {
        switchToTab(TabHoster);
        event->acceptProposedAction();
        return;
    }
#endif
#ifdef EMULE_HAVE_BITTORRENT
    // BitTorrent off: the drop is taken, and the prompt names the switch
    if (m_torrentPanel && !gui::torrentDropFiles(event->mimeData()).isEmpty() && !thePrefs.btEnabled()) {
        event->acceptProposedAction();
        // not modal inside the drop: the drag source waits for it
        QTimer::singleShot(0, this, [this] { std::ignore = requireBitTorrent(); });
        return;
    }
    if (m_torrentPanel && m_torrentPanel->acceptTorrentDrop(event->mimeData())) {
        switchToTab(TabTorrents);
        event->acceptProposedAction();
        return;
    }
#endif
    if (m_usenetPanel == nullptr)
        return;
    // Usenet off: same as BitTorrent above
    if (!gui::nzbDropCandidates(event->mimeData()).isEmpty() && !thePrefs.usenetEnabled()) {
        event->acceptProposedAction();
        QTimer::singleShot(0, this, [this] { std::ignore = requireUsenet(); });
        return;
    }
    if (!m_usenetPanel->acceptNzbDrop(event->mimeData()))
        return;

    // Switch to where the result of the drop is, so it does not vanish into a
    // tab the user is not looking at.
    switchToTab(TabUsenet);
    event->acceptProposedAction();
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    // Closing exits, as in MFC (OnClose → CanClose, EmuleDlg.cpp:1616,1632-1650).
    // closeToTray (qBittorrent, off by default) hides instead — but only for the user's
    // own close (title bar, Alt+F4: spontaneous). Tray Exit, Cmd/Ctrl+Q, forced and
    // app-wide quits still exit, so the app can always be quit.
    if (thePrefs.closeToTray() && event->spontaneous()
        && !m_quitRequested && !s_quitWithoutPrompt && ensureTrayIconShown()) {
        event->ignore();
        hide();
        return;
    }
    if (thePrefs.promptOnExit() && !s_quitWithoutPrompt && !s_exitConfirmed) {
        // MFC restores the window before asking, so the question is never hidden
        if (!isVisible() || isMinimized()) {
            restoreWindow();
        }
        // Says whether the core goes down too (#106)
        const auto& attach = CoreAttachment::instance();
        const QString question = attach.stopsOnExit()
            ? tr("Are you sure you want to exit eMule?\n\nThe core is attached: it stops "
                 "with the GUI, and so do all downloads and uploads.")
            : tr("Are you sure you want to exit eMule?\n\nThe core is detached: it keeps "
                 "running with all downloads and uploads. Open eMule again to reconnect.");
        auto result = QMessageBox::question(
            this,
            tr("Confirm Exit"),
            question,
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
        if (result != QMessageBox::Yes) {
            m_quitRequested = false;   // the next title-bar close may go to the tray again
            event->ignore();
            return;
        }
    }
    s_exitConfirmed = true;
    theUiState.captureMainWindow(this);
    // Flush here as well as after exec() returns: anything that ends the process
    // another way (crash, kill, logout) would otherwise lose the whole session's
    // layout — column widths above all.
    theUiState.save();
    if (m_searchPanel)
        m_searchPanel->saveSearches();
    QMainWindow::closeEvent(event);
    // Explicit quit — on macOS the QSystemTrayIcon keeps the event loop alive
    // even after the last window is closed, preventing aboutToQuit from firing.
    // Queued: when this close is part of a quit already (signal, Cmd+Q), a nested
    // quit is a second [NSApp terminate:] and AppKit then calls exit() from inside
    // the loop (QThreadStorage warning). That quit ends the loop first, so this never runs.
    QTimer::singleShot(0, qApp, &QCoreApplication::quit);
}

void MainWindow::showCoreStartProblem(CoreStartWatch::Problem problem)
{
    using Problem = CoreStartWatch::Problem;

    if (m_coreProblemBox) {
        m_coreProblemBox->close();   // WA_DeleteOnClose
        m_coreProblemBox = nullptr;
    }
    if (problem == Problem::None || !m_ipc)
        return;

    const QString where = QStringLiteral("%1:%2").arg(argStr(m_ipc->daemonHost()), argStr(m_ipc->daemonPort()));
    QString text;
    switch (problem) {
    case Problem::CoreExited: {
        text = tr("The eMule core stopped right after it was started.");
        // The core's console is hidden: what it left in the config dir is all we have
        const QString configDir = AppConfig::configDir();
        const QString reason = AppConfig::readCoreStartFailure(configDir);
        text += QStringLiteral("\n\n")
              + (reason.isEmpty()
                     ? tr("It left no reason, so it may have crashed. Crash reports go to %1.")
                           .arg(QDir::toNativeSeparators(configDir + QStringLiteral("/crashes")))
                     : tr("Reason: %1").arg(reason));
        break;
    }
    case Problem::NoAnswer:
        text = tr("The eMule core at %1 accepts the connection but does not answer. "
                  "It may be busy or stuck.").arg(where);
        break;
    case Problem::Unreachable:
        text = tr("No eMule core is reachable at %1.").arg(where);
        break;
    case Problem::Refused:
        text = tr("The eMule core at %1 refused the connection: %2")
                   .arg(where, m_ipc->refusalText());
        break;
    case Problem::None:
        return;
    }
    logWarning(text);

    // Not modal and never exec(): this is raised from a timer while the IPC client
    // keeps retrying, and the rest of the window has to stay usable.
    auto* box = new QMessageBox(QMessageBox::Warning, tr("eMule Core"), text,
                                QMessageBox::NoButton, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setModal(false);
    // A core that is gone does not come back by waiting (the one automatic
    // relaunch is already spent by now): only Retry starts it again
    box->setInformativeText(problem == Problem::CoreExited
                                ? tr("Click Retry to start it again.")
                                : tr("eMule keeps trying in the background."));
    auto* retry = box->addButton(tr("Retry"), QMessageBox::AcceptRole);
    auto* openLog = box->addButton(tr("Open Log"), QMessageBox::ActionRole);
    auto* quit = box->addButton(tr("Quit"), QMessageBox::DestructiveRole);
    box->addButton(QMessageBox::Close);
    connect(retry, &QAbstractButton::clicked, this, &MainWindow::coreRetryRequested);
    connect(openLog, &QAbstractButton::clicked, this, [this] {
        // The log pane lives on the Servers page
        restoreWindow();
        switchToTab(TabServers);
    });
    connect(quit, &QAbstractButton::clicked, this, &MainWindow::forceQuit);
    m_coreProblemBox = box;
    ModalHost::show(box);   // over Options too
}

void MainWindow::notifyLogEntry(const QString& text)
{
    constexpr qint64 kMinGapMs = 5000;   // as long as one balloon stays up
    if (m_lastLogNotify.isValid() && m_lastLogNotify.elapsed() < kMinGapMs)
        return;
    m_lastLogNotify.start();
    showNotification(tr("Log Entry"), text);
}

void MainWindow::forceQuit()
{
    m_quitRequested = true;
    close();
}

void MainWindow::quitWithoutPrompt()
{
    s_quitWithoutPrompt = true;
}

bool MainWindow::exitConfirmed()
{
    return s_exitConfirmed;
}

void MainWindow::setRelatedSearchSupported(bool supported)
{
    if (m_transferPanel)
        m_transferPanel->setRelatedSearchSupported(supported);
    if (m_searchPanel)
        m_searchPanel->setRelatedSearchSupported(supported);
}

void MainWindow::startMinimized(bool maximized)
{
    // The window state survives being hidden, so a later restore lands maximized
    if (maximized)
        setWindowState(windowState() | Qt::WindowMaximized);
    if (thePrefs.minimizeToTray() && ensureTrayIconShown())
        return;   // stays hidden; the tray icon is the way in
    showMinimized();
}

void MainWindow::restoreWindow(const QString& activationToken)
{
    // Wayland (GNOME): no request un-minimizes a window, Qt never learns it was
    // minimized, and activation needs a token from the user's click. From the tray
    // the window just stayed down. With a token the compositor raises it (Qt reads
    // the variable in requestActivate); without one, remap it: a new map comes up.
    const bool wayland = QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
    if (wayland) {
        if (!activationToken.isEmpty())
            qputenv("XDG_ACTIVATION_TOKEN", activationToken.toUtf8());
        else if (isVisible() && !isActiveWindow() && !QApplication::activeModalWidget())
            hide();
    }

    // Not showNormal(): that drops maximized/fullscreen, so every restore came back
    // at the normal size. Only the minimized bit goes.
    Qt::WindowStates state = (windowState() | m_stateBeforeMinimize | std::exchange(m_trayHiddenState, {}))
        & ~Qt::WindowMinimized;
    if (state.testFlag(Qt::WindowFullScreen))
        state &= ~Qt::WindowMaximized;
    // X11: un-minimizing a hidden window maps it behind Qt's back
    // (QXcbWindow::setWindowState), so it is never painted and the compositor shows
    // stale pixels of another app (issue #24). Map it iconic first, then de-iconify.
    if (!isVisible() && QGuiApplication::platformName() == QLatin1String("xcb"))
        show();
    // Wayland: mapping already activates (QWaylandXdgSurface::requestActivateOnShow,
    // takes the token too); activateWindow() on top asked for a 2nd token
    const bool mapsNow = !isVisible();
    m_restoreRequested.start();
    setWindowState(state);
    show();
    raise();
    if (!(wayland && mapsNow))
        activateWindow();
}

void MainWindow::setAlwaysOnTop(bool on)
{
    theUiState.setMainAlwaysOnTop(on);
    applyAlwaysOnTop();
}

bool MainWindow::alwaysOnTopEffective()
{
    // Wayland: no protocol lets a client pin itself, Qt drops the hint
    return theUiState.mainAlwaysOnTop() && thePrefs.showExtControls() && !isWaylandPlatform();
}

void MainWindow::updateClickNLoad()
{
#ifdef EMULE_HAVE_HOSTER_JD
    if (m_clickNLoad)
        m_clickNLoad->setEnabled(theUiState.clickNLoad() && m_hosterPanel && m_hosterPanel->hostersEnabled(),
                                 theUiState.clickNLoadPort());
#else
    if (m_clickNLoad)
        m_clickNLoad->setEnabled(false, theUiState.clickNLoadPort());   // no resolver: nothing takes the links
#endif
}

void MainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);
    // Theme switch: role colours have a light and a dark value
    if (event->type() == QEvent::ThemeChange || event->type() == QEvent::PaletteChange) {
        for (QLabel* label : {m_statusEd2k, m_statusKad, m_statusEd3k}) {
            if (const QVariant role = label ? label->property("textRole") : QVariant{}; role.isValid())
                setStatusRole(label, role.toInt());
        }
        updateAttachIndicator();   // drawn in the text colour
        return;
    }
    // MFC CTrayDialog::OnSysCommand (TrayDialog.cpp:255-268): with the preference on,
    // minimizing hides to the tray. Deferred, because hiding inside the state change
    // leaves some platforms' minimize animation half done.
    if (event->type() != QEvent::WindowStateChange)
        return;
    if (!isMinimized()) {
        m_stateBeforeMinimize = Qt::WindowNoState;
        m_restoreRequested.invalidate();   // restore done
        return;
    }
    // Some platforms drop the maximized bit while minimized; keep it for the restore
    const Qt::WindowStates before = static_cast<QWindowStateChangeEvent*>(event)->oldState();
    if (!before.testFlag(Qt::WindowMinimized))
        m_stateBeforeMinimize = before & (Qt::WindowMaximized | Qt::WindowFullScreen);
    if (trayInUse() && thePrefs.minimizeToTray()) {
        // X11: restoreWindow() maps the window iconic first, and the WM's WM_STATE
        // for that arrives after the de-iconify request — a stale "minimized" that
        // hid the window again mid-animation (issue #40). Hold off until the WM
        // has had time to answer the restore.
        constexpr qint64 kRestoreGraceMs = 2000;
        const qint64 wait = m_restoreRequested.isValid()
            ? std::max<qint64>(0, kRestoreGraceMs - m_restoreRequested.elapsed())
            : 0;
        // Re-checked: a restore may already have happened by the time this runs
        QTimer::singleShot(wait, this, [this] {
            // no icon in the shell (Server 2019): stay on the taskbar, else orphaned
            if (isMinimized() && ensureTrayIconShown())
                hide();
        });
    }
}

void MainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    m_trayHiddenState = Qt::WindowNoState;   // restoreWindow() already used it; any other show drops it
    applyAlwaysOnTop();   // saved pin: the native window exists from here on
    // windowHandle() exists from the first show on and survives hide()
    if (m_waylandMinimizeHooked || !QGuiApplication::platformName().startsWith(QLatin1String("wayland")))
        return;
    if (QWindow* handle = windowHandle()) {
        connect(handle, &QWindow::windowStateChanged, this, &MainWindow::onWaylandWindowStateChanged);
        m_waylandMinimizeHooked = true;
    }
}

void MainWindow::checkForUpdates(bool manual)
{
    if (!m_versionChecker)
        return;
    m_versionChecker->setLastCheck(theUiState.lastVersionCheck());
    if (manual)
        m_versionChecker->checkNow();
    else
        m_versionChecker->checkIfDue();
}

void MainWindow::startVersionChecks()
{
    if (!m_versionChecker)
        return;
    // Re-seeding on every call is deliberate: uistate.yml is the source of truth and
    // may have been rewritten since the last tick.
    m_versionChecker->setLastCheck(theUiState.lastVersionCheck());
    m_versionChecker->startPeriodicChecks();

    // Not now: the core learns peers' versions as it connects to them
    if (!m_peerNoticeTimer) {
        constexpr int kPeerNoticeTickMs = 10 * 60 * 1000;
        m_peerNoticeTimer = new QTimer(this);
        connect(m_peerNoticeTimer, &QTimer::timeout, this, &MainWindow::checkPeerVersions);
        m_peerNoticeTimer->start(kPeerNoticeTickMs);
    }
}

void MainWindow::checkCoreVersion()
{
    if (!m_ipc || !m_ipc->isConnected() || m_ipc->coreUpdatesThisGui())
        return;
    const QString core = m_ipc->coreVersion();
    const QString current = QCoreApplication::applicationVersion();
    if (!VersionChecker::isNewer(core, current) || theUiState.coreNewerNotice() == core)
        return;
    logWarning(QStringLiteral("The core runs eMule Qt %1, this GUI is older (%2): update it").arg(core, current));
    // The container's GUI comes with its image, there is nothing to install
    if (qEnvironmentVariableIntValue("EMULEQT_DOCKER_GUI") == 1)
        return;
    theUiState.setCoreNewerNotice(core);   // once per version, the title keeps saying it

    delete m_coreNewerBox;   // the core moved on while the last one was open
    auto* box = new QMessageBox(QMessageBox::Information, tr("Core Is Newer"),
                                tr("The core at %1 runs eMule Qt %2, but this GUI is still %3. "
                                   "Update the GUI to the same version.")
                                    .arg(argStr(m_ipc->daemonHost()), core, current),
                                QMessageBox::NoButton, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setModal(false);
    box->setInformativeText(tr("Open the eMule Qt website?"));
    auto* open = box->addButton(QMessageBox::Yes);
    box->setEscapeButton(box->addButton(tr("Later"), QMessageBox::RejectRole));
    connect(open, &QAbstractButton::clicked, this, [] { QDesktopServices::openUrl(QUrl(QString(kWebsiteUrl))); });
    m_coreNewerBox = box;
    ModalHost::show(box);
}

void MainWindow::checkPeerVersions()
{
    const auto due = [this] {
        return thePrefs.newerPeersNotice() && thePrefs.ed3kEnabled() && m_ipc && m_ipc->isConnected()
            && !m_ipc->coreUpdatesThisGui() && !m_peerNoticeBox
            && VersionChecker::isPeerNoticeDue(VersionManifest::buildDate(), theUiState.lastVersionCheck(),
                                               theUiState.lastPeerNotice(), QDateTime::currentSecsSinceEpoch());
    };
    if (!due())
        return;
    m_ipc->sendPoll(this, Ipc::IpcMessage(Ipc::IpcMsgType::GetEd3kKadContacts), [this, due](const Ipc::IpcMessage& resp) {
        if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0) || !due())
            return;
        const QString current = QCoreApplication::applicationVersion();
        const QString newer = VersionChecker::newerPeerVersion(resp.fieldArray(1), current);
        if (newer.isEmpty())
            return;
        theUiState.setLastPeerNotice(QDateTime::currentSecsSinceEpoch());
        logInfo(QStringLiteral("ed3k nodes run eMule Qt %1 or newer (current: %2)").arg(newer, current));

        // Peers name their own version: only a hint, never the "Update Required" dialog
        auto* box = new QMessageBox(QMessageBox::Information, tr("Newer Version in Use"),
                                    tr("Other nodes on the ed3k network run eMule Qt %1 or newer. You are running %2, "
                                       "and there was no version check in the last %3 days.")
                                        .arg(newer, current, argStr(VersionChecker::kPeerNoticeDays)),
                                    QMessageBox::NoButton, this);
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setModal(false);
        box->setInformativeText(tr("Check for a new version now?"));
        auto* check = box->addButton(tr("Check Now"), QMessageBox::AcceptRole);
        box->setEscapeButton(box->addButton(tr("Later"), QMessageBox::RejectRole));
        connect(check, &QAbstractButton::clicked, this, [this] { checkForUpdates(true); });
        m_peerNoticeBox = box;
        ModalHost::show(box);
    });
}

#ifdef Q_OS_WIN
bool MainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
    // Taskbar button (re)created: first show, back from the tray, Explorer restart
    if (m_taskbarProgress && eventType == "windows_generic_MSG"
        && TaskbarProgress::isTaskbarButtonCreated(message))
        m_taskbarProgress->reinitialize();
    return QMainWindow::nativeEvent(eventType, message, result);
}
#endif

bool MainWindow::eventFilter(QObject* obj, QEvent* event)
{
    // App-wide quit (macOS Dock/menu Quit, session end) closes all windows next
    if (obj == qApp) {
        if (event->type() == QEvent::Quit)
            m_quitRequested = true;
        return false;
    }
    // Pinned: every other window of ours opens above it, else a modal hides behind it
    if (event->type() == QEvent::Show && obj != this && obj->isWidgetType()
        && windowFlags().testFlag(Qt::WindowStaysOnTopHint))
        liftAbovePinned(static_cast<QWidget*>(obj), true);
    // status bar width or its panes changed: full network states or short names
    if ((event->type() == QEvent::Resize || event->type() == QEvent::LayoutRequest)
        && obj == statusBar()) {
        updateNetworkPaneTexts();
        return false;
    }
    if (event->type() == QEvent::MouseButtonDblClick) {
        if (obj == m_statusEd3k) {
            showEd3kNetworkInfo();
            return true;
        }
        if (obj == m_statusEd2k || obj == m_statusKad || obj == m_statusUsersWidget) {
            showNetworkInfo();
            return true;
        }
        if (obj == m_statusFreeSpaceWidget) {
            openFreeSpaceDisk();
            return true;
        }
        if (obj == m_statusUpDownWidget) {
            switchToTab(TabStatistics);
            return true;
        }
        if (obj == m_statusChat) {
            if (!m_unreadTabs.contains(TabMessages) && m_unreadTabs.contains(TabIRC)) {
                if (m_ircPanel)
                    m_ircPanel->showFirstUnread();
                switchToTab(TabIRC);
            } else {
                if (m_messagesPanel)
                    m_messagesPanel->showFirstUnread();
                switchToTab(TabMessages);
            }
            return true;
        }
        if (obj == m_statusSpeed) {
            showSpeedPopup();
            return true;
        }
        // MFC CMuleStatusBarCtrl::OnLButtonDblClk (MuleStatusBarCtrl.cpp:53-59, :70-71)
        if (obj == m_statusMsg) {
            QMessageBox::information(this, tr("eMule Log"), m_statusMsg->text());
            return true;
        }
        if (obj == m_statusUss) {
            showOptionsDialog(OptionsDialog::PageExtended);
            return true;
        }
        if (obj == m_statusAttach) {
            CoreAttachment::instance().toggle();
            return true;
        }
        if (obj == m_statusReconnect) {
            emit coreConnectRequested();
            return true;
        }
    }
    return QMainWindow::eventFilter(obj, event);
}

// ---------------------------------------------------------------------------
// Clipboard monitoring — prompt user when ed2k/ed3k file links or magnets are copied
// ---------------------------------------------------------------------------

void MainWindow::onClipboardChanged()
{
    const QString text = QApplication::clipboard()->text().trimmed();
    checkHosterClipboard(text);

    // MFC guards SearchClipboard() with the same preference (srchybrid/UploadQueue.cpp:925).
    // Read it here rather than gating the connect() so Options changes take effect at once.
    if (!thePrefs.watchClipboard4ED2KLinks())
        return;

    if (text.isEmpty() || text == m_lastClipboardContents)
        return;

    // Our own "Copy eD2K Link" etc. — never import it back (MFC IgnoreClipboardLinks, #59)
    if (Clipboard::isOwnText(text)) {
        m_lastClipboardContents = text;
        return;
    }

    // an ed3k room link: asked, joined, its tab shown (other ed3k links stay manual)
    if (thePrefs.ed3kEnabled() && m_ircPanel) {
        if (const QString room = Clipboard::linksIn(text, {QLatin1StringView("ed3k:room?")}).value(0); !room.isEmpty()) {
            if (!m_ipc || !m_ipc->isConnected())
                return;   // as below: the reconnect re-check picks it up
            m_lastClipboardContents = text;
            // a room we're in: nothing to do, no tab, no notice (copying links to invite is common)
            if (m_ircPanel->isEd3kRoomMember(room))
                return;
            if (m_ircPanel->openEd3kRoomLink(room))
                switchToTab(TabIRC);
            return;
        }
    }

    // Check if any line contains a link we act on. HTTP Cache configuration links
    // count: copying one off a server's install page is how it is meant to be
    // used, and Ed2kLinkImporter always confirms before storing anything.
    // ed3k file links and BitTorrent magnets too: the importer asks once for all of them
    const auto kinds = Ed2kLinkImporter::linkKindsIn(text);
#ifdef EMULE_HAVE_BITTORRENT
    const bool magnets = thePrefs.btEnabled() && Ed2kLinkImporter::hasClipboardMagnet(text);
#else
    constexpr bool magnets = false;
#endif
    const bool ed3kFiles = thePrefs.ed3kEnabled() && Ed2kLinkImporter::hasEd3kClipboardFileLink(text);
    if (!(kinds & (Ed2kLinkImporter::LinkKind::File | Ed2kLinkImporter::LinkKind::HttpCache)) && !ed3kFiles && !magnets) {
        m_lastClipboardContents = text;  // nothing here for us; never look at it again
        return;
    }

    // Both halves of the import are the daemon's work — the known-file lookup and the
    // HTTP Cache handshake both go over IPC — so before the connection is up there is
    // nothing to import. Leave the text unrecorded and let the re-check wired to
    // IpcClient::connected in setIpcClient() pick it up: this window is real, the
    // MainWindow exists long before main() attaches an IpcClient to it, and recording
    // the text here would consume the only chance this link ever gets.
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // Set before the import, not after: it is what stops the next trigger — an
    // activation, a reconnect — from re-entering while the confirmation box is open.
    m_lastClipboardContents = text;

    // Automatic: files we already have — including ones only the daemon knows about, such as
    // completed-but-unshared and cancelled downloads — are skipped without a prompt. Copying
    // the link of a file we already hold must never offer to download it.
    Ed2kLinkImporter::importLinks(
        text, m_ipc, this,
        Ed2kLinkImporter::Source::Automatic,
        Ed2kLinkImporter::Prompt::Ask,
        [this](const Ed2kLinkImporter::Result& result) {
            // Skips report themselves — the importer logs them and posts to the status bar,
            // the same way for every import source.
            if (result.added > 0)
                switchToTab(TabTransfers);
        });
}

void MainWindow::checkHosterClipboard(const QString& text)
{
#ifndef EMULE_HAVE_HOSTER_JD
    Q_UNUSED(text)
#else
    if (!m_hosterPanel || !m_hosterPanel->watchesClipboard() || !m_ipc || !m_ipc->isConnected())
        return;
    if (text.isEmpty() || text == m_lastHosterClipboard)
        return;
    m_lastHosterClipboard = text;
    // our own "Copy link" is never taken back
    if (Clipboard::isOwnText(text))
        return;
    static const QRegularExpression http(QStringLiteral(R"(https?://)"), QRegularExpression::CaseInsensitiveOption);
    if (!text.contains(http))
        return;
    // an emule-qt.org/open/# web link carries its link in the fragment: no page to fetch
    if (WebShareLink::openUrlPattern().match(text).hasMatch())
        return;
    // the core crawls only links a plugin takes; the rest (any web page) is dropped quietly
    m_hosterPanel->grabLinks(text, tr("Clipboard"), true);
#endif
}

// ---------------------------------------------------------------------------
// Tools menu
// ---------------------------------------------------------------------------

void MainWindow::buildToolsMenu()
{
    m_toolsMenu->clear();

    m_toolsMenu->addAction(
        skinIcon(QStringLiteral(":/icons/Incoming.ico")),
        tr("&Open Incoming Folder..."),
        this, &MainWindow::onOpenIncomingFolder);

    // The same folder as above, but through the core's own browse page: it lists
    // every category folder and offers play/download links the file manager has
    // no equivalent for, so it is worth reaching even with a local core.
    m_toolsMenu->addAction(
        skinIcon(QStringLiteral(":/icons/DownloadsFolder.ico")),
        tr("Open Downloads Folder in Browser"),
        this, &MainWindow::onOpenDownloadsFolderInBrowser);

    m_toolsMenu->addAction(
        skinIcon(QStringLiteral(":/icons/Wizard.ico")),
        tr("eMule First Runtime Wizard..."),
        this, &MainWindow::onFirstTimeWizard);

    m_toolsMenu->addAction(
        skinIcon(QStringLiteral(":/icons/Convert.ico")),
        tr("Import Downloads (eM,eD,ON)..."),
        this, &MainWindow::onImportDownloads);

    // #268, #371, extended controls only (declutter switch)
    if (thePrefs.showExtControls()) {
        m_toolsMenu->addAction(
            skinIcon(QStringLiteral(":/icons/Incoming.ico")),
            tr("Backup Config..."),
            this, &MainWindow::onBackupConfig);
        m_toolsMenu->addAction(
            skinIcon(QStringLiteral(":/icons/Convert.ico")),
            tr("Restore Config..."),
            this, &MainWindow::onRestoreConfig);
    }

    m_toolsMenu->addAction(
        skinIcon(QStringLiteral(":/icons/IPFilter.ico")),
        tr("IP Filter..."),
        this, &MainWindow::onIPFilter);

    m_toolsMenu->addAction(
        skinIcon(QStringLiteral(":/icons/eD2kLinkPaste.ico")),
        TransferPanel::pasteLinksText() + QStringLiteral("..."),
        this, &MainWindow::onPasteLinks);

    // The panel's own action, not a copy: both menus then show one text, one
    // icon and one enabled state. addAction(QAction*) does not take ownership,
    // and this menu is cleared and rebuilt on every aboutToShow, so re-adding it
    // is safe.
    if (m_usenetPanel && !isTabHidden(TabUsenet))
        m_toolsMenu->addAction(m_usenetPanel->addNzbUrlAction());
#ifdef EMULE_HAVE_BITTORRENT
    if (m_torrentPanel && !isTabHidden(TabTorrents))
        m_toolsMenu->addAction(m_torrentPanel->addMagnetAction());
#endif
#ifdef EMULE_HAVE_HOSTER_JD
    if (m_hosterPanel && !isTabHidden(TabHoster))
        m_toolsMenu->addAction(m_hosterPanel->addLinksAction());
#endif

    m_toolsMenu->addSeparator();

    m_toolsMenu->addAction(
        skinIcon(QStringLiteral(":/icons/Web.ico")),
        tr("Open WebUI"),
        this, &MainWindow::onOpenWebUi);

    m_toolsMenu->addAction(
        skinIcon(QStringLiteral(":/icons/Web.ico")),
        tr("Submit Bug Report..."),
        this, &MainWindow::onSubmitBugReport);

    m_toolsMenu->addSeparator();

    // Links submenu
    auto* linksMenu = m_toolsMenu->addMenu(
        skinIcon(QStringLiteral(":/icons/Web.ico")), tr("Links"));
    linksMenu->addAction(tr("eMule Homepage"), this, [] {
        QDesktopServices::openUrl(QUrl(QString(kWebsiteUrl)));
    });
    linksMenu->addAction(tr("Features"), this, [] {
        QDesktopServices::openUrl(QUrl(QString(kWebsiteUrl) + QStringLiteral("/features/")));
    });
    linksMenu->addAction(tr("Version Check"), this, [this] {
        checkForUpdates(true);
    });
    // The general web services and their editor (MFC EmuleDlg.cpp:2598-2600)
    linksMenu->addSeparator();
    WebServices::instance().populateGeneralMenu(linksMenu);
    linksMenu->addAction(tr("Edit Web Services..."), this, [this] {
        TextFileEditDialog::editWebServices(m_ipc, this);
    });

    // Scheduler submenu
    auto* schedMenu = m_toolsMenu->addMenu(
        skinIcon(QStringLiteral(":/icons/Scheduler.ico")), tr("Scheduler"));

    const bool schedOn = thePrefs.schedulerEnabled();
    schedMenu->addAction(
        schedOn ? tr("Disable Scheduler") : tr("Enable Scheduler"),
        this, &MainWindow::onSchedulerToggle);

    // Fetch schedule entries from daemon and append them. Guarded: reopening the menu
    // before the reply clears it, which deletes this submenu.
    if (m_ipc && m_ipc->isConnected()) {
        Ipc::IpcMessage req(Ipc::IpcMsgType::GetSchedules);
        m_ipc->sendRequest(std::move(req),
                           [schedMenu = QPointer<QMenu>(schedMenu)](const Ipc::IpcMessage& resp) {
            if (!schedMenu || !resp.fieldBool(0))
                return;
            const QCborMap data = resp.fieldMap(1);
            const QCborArray schedArr = data.value(QStringLiteral("schedules")).toArray();
            if (schedArr.isEmpty())
                return;
            schedMenu->addSeparator();
            for (const auto& item : schedArr) {
                const QCborMap m = item.toMap();
                const QString title = m.value(QStringLiteral("title")).toString();
                auto* act = schedMenu->addAction(title);
                act->setEnabled(false);
            }
        });
    }
}

void MainWindow::onOpenIncomingFolder()
{
    // Shared by the toolbar button, the Tools menu and MiniMule. Against a remote
    // core the incoming path names the *daemon's* filesystem, so the decision of
    // what to open lives in one place for all three.
    openIncomingFolder(m_ipc, m_streamToken);
}

void MainWindow::onOpenDownloadsFolderInBrowser()
{
    // Not gated on webServerEnabled(): the browse route is registered whatever the
    // web UI and REST flags say, so the only thing that can stop it is an
    // unreachable listener or a token that has not arrived yet.
    const QString reason = incomingBrowseUnavailableReason(m_ipc, m_streamToken);
    if (!reason.isEmpty()) {
        QMessageBox::warning(this, tr("Cannot Open Downloads Folder"), reason);
        return;
    }

    openIncomingInBrowser(m_ipc, m_streamToken);
}

void MainWindow::onOpenWebUi()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Cannot Open Web Interface"),
                             tr("Not connected to the core."));
        return;
    }

    // The core serves the UI only while this is on (DaemonApp::startWebServer),
    // so opening the URL anyway would land the browser on a refused connection.
    if (!thePrefs.webServerEnabled()) {
        QMessageBox box(QMessageBox::Warning, tr("Web Interface Disabled"),
                        tr("The web interface is disabled.\n\n"
                           "Enable it under Options → Web Interface, then try again."),
                        QMessageBox::Cancel, this);
        auto* openOptions = box.addButton(tr("Open Options"), QMessageBox::AcceptRole);
        box.setDefaultButton(openOptions);
        box.exec();
        if (box.clickedButton() == openOptions)
            showOptionsDialog(OptionsDialog::PageWebInterface);
        return;
    }

    QDesktopServices::openUrl(QUrl(daemonWebUiUrl(m_ipc)));
}

void MainWindow::onImportDownloads()
{
    ImportDownloadsDialog dlg(m_ipc, this);
    dlg.exec();
}

void MainWindow::onFirstTimeWizard()
{
    if (m_firstStartWizard) {
        m_firstStartWizard->raise();
        m_firstStartWizard->activateWindow();
        return;
    }

    m_firstStartWizard = new FirstStartWizard(m_ipc, this);
    m_firstStartWizard->setAttribute(Qt::WA_DeleteOnClose);
    // Once is once: cancelling counts, as in MFC. Tools > wizard reopens it.
    connect(m_firstStartWizard, &QDialog::finished, this, [this](int result) {
        const bool firstRun = !theUiState.firstStartWizardDone();
        theUiState.setFirstStartWizardDone(true);
        // Held back until now, so nothing is claimed before the user could say no (#111).
        // Fresh install closed without Finish: the defaults, every type claimed. Old
        // profiles never get here, they adopt what is claimed (#153). A no-op when
        // reopened from Tools unchanged.
        // A --config profile cancelled claims nothing: the entries start the default one.
        const bool menuOn = m_firstStartWizard && m_firstStartWizard->menuEntryTurnedOn();
        if (firstRun && result != QDialog::Accepted && isSecondaryProfile()) {
            claimNoFileTypes();
            applyDesktopIntegration();
        } else if (firstRun && result != QDialog::Accepted) {
            claimAllFileTypes();
        } else {
            applyDesktopIntegration(firstRun || menuOn);
        }
        // Lists built on the old showExtControls pick up the wizard's choice
        if (result == QDialog::Accepted) {
            m_transferPanel->applyDisplayOptions();
            m_sharedFilesPanel->applyDisplayOptions();
            m_searchPanel->applyDisplayOptions();
            applyAlwaysOnTop();
            applyFeatureSwitches();   // tabs of the networks just switched on or off
        }
        // A core launched for the wizard waits with its auto-connect. Sent after the
        // wizard's SetPreferences, so the ports are rebound first. No-op otherwise.
        if (m_ipc && m_ipc->isConnected())
            m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::ReleaseConnectHold));
    });
    // Modal show(), not exec(): no nested event loop for a quit to unwind through.
    // Not open() either — that makes it a sheet on macOS.
    m_firstStartWizard->setModal(true);
    m_firstStartWizard->show();
}

void MainWindow::maybeShowFirstStartWizard()
{
    if (!m_firstStartWizardAllowed || theUiState.firstStartWizardDone() || m_firstStartWizard)
        return;

    // Off the socket-read stack that delivered connected()
    QTimer::singleShot(0, this, [this] {
        if (theUiState.firstStartWizardDone())
            return;
        logInfo(QStringLiteral("First start: opening the First Runtime Wizard."));
        onFirstTimeWizard();
    });
}

void MainWindow::onIPFilter()
{
    // MFC MP_HM_IPFILTER opens CIPFilterDlg, not the options page
    IPFilterDialog dlg(m_ipc, this);
    dlg.exec();
}

void MainWindow::onBackupConfig()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Backup Config"), tr("Not connected to the core."));
        return;
    }
    // on the core's disk: a remote core gets its folder tree
    const QString dir = FolderPickerDialog::getExistingDirectory(
        this, m_ipc, QStringLiteral("backupConfig"), tr("Backup Config: folder for the backup"), {},
        QDir::homePath());
    if (!dir.isEmpty())
        requestConfigBackup(dir, false);
}

void MainWindow::requestConfigBackup(const QString& dir, bool allowReadable)
{
    Ipc::IpcMessage req(Ipc::IpcMsgType::BackupConfig);
    req.append(dir);
    req.append(allowReadable);
    m_ipc->sendRequest(std::move(req), [self = QPointer<MainWindow>(this), dir](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        if (!resp.fieldBool(0) && resp.fieldBool(2)) {
            // a FAT drive or the like. Not exec(): this is an IPC reply (AsyncMessageBox.h)
            auto* box = new QMessageBox(QMessageBox::Warning, tr("Backup Config"),
                                        tr("The backup holds your keys and passwords, and this drive cannot "
                                           "protect them: anybody who gets hold of it can read them.\n\n"
                                           "Back up to %1 anyway?").arg(QDir::toNativeSeparators(dir)),
                                        QMessageBox::Yes | QMessageBox::No, self);
            box->setTextFormat(Qt::PlainText);
            box->setDefaultButton(QMessageBox::No);
            box->setAttribute(Qt::WA_DeleteOnClose);
            connect(box, &QMessageBox::finished, self, [self, dir](int answer) {
                if (answer == QMessageBox::Yes && self->m_ipc && self->m_ipc->isConnected())
                    self->requestConfigBackup(dir, true);
            });
            ModalHost::open(box);
            return;
        }
        if (!resp.fieldBool(0)) {
            AsyncMessageBox::warning(self, tr("Backup Config"),
                                 tr("The backup failed: %1").arg(resp.fieldString(1)));
            return;
        }
        const QCborMap m = resp.fieldMap(1);
        const QString folder = QDir::toNativeSeparators(m.value(QStringLiteral("folder")).toString());
        QString text = tr("Config backed up to\n%1\n\n%2 files, %3.")
                           .arg(argStr(folder),
                                argStr(m.value(QStringLiteral("files")).toInteger()),
                                argStr(formatByteSize(m.value(QStringLiteral("bytes")).toInteger())));
        if (const auto failed = m.value(QStringLiteral("failed")).toInteger(); failed > 0)
            text += u'\n' + tr("%1 files could not be copied, see the log.").arg(failed);
        text += QStringLiteral("\n\n") + tr("To restore: Tools > Restore Config.");
        AsyncMessageBox::information(self, tr("Backup Config"), text);
    });
}

void MainWindow::onRestoreConfig()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Restore Config"), tr("Not connected to the core."));
        return;
    }
    // the folder backups were made in last
    const QString dir = FolderPickerDialog::getExistingDirectory(
        this, m_ipc, QStringLiteral("backupConfig"), tr("Restore Config: the eMuleQt-config-... folder of the backup"),
        {}, QDir::homePath());
    if (dir.isEmpty() || !m_ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::InspectConfigBackup);
    req.append(dir);
    m_ipc->sendRequest(std::move(req), [self = QPointer<MainWindow>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            AsyncMessageBox::warning(self, tr("Restore Config"),
                                     tr("This folder cannot be restored: %1").arg(resp.fieldString(1)));
            return;
        }
        self->confirmConfigRestore(resp.fieldMap(1));
    });
}

void MainWindow::confirmConfigRestore(const QCborMap& info)
{
    const auto text = [&info](QLatin1StringView key) { return info.value(key).toString(); };
    const auto number = [&info](QLatin1StringView key) { return info.value(key).toInteger(); };
    const QString folder = text(QLatin1StringView("folder"));
    const QString version = text(QLatin1StringView("version"));

    const QHash<QString, QString> names{
        {QStringLiteral("settings"), tr("settings and categories")},
        {QStringLiteral("identity"), tr("identity keys")},
        {QStringLiteral("credits"), tr("credits")},
        {QStringLiteral("knownFiles"), tr("known files")},
        {QStringLiteral("ed3k"), QStringLiteral("ed3k")},
        {QStringLiteral("torrents"), tr("torrents")},
        {QStringLiteral("usenet"), QStringLiteral("Usenet")},
    };
    QStringList parts;
    for (const QCborValue& p : info.value(QLatin1StringView("parts")).toArray())
        if (const QString name = names.value(p.toString()); !name.isEmpty())
            parts.append(name);

    QStringList lines{
        QDir::toNativeSeparators(folder),
        QString(),
        tr("Made: %1").arg(epochToDisplayString(number(QLatin1StringView("created")))),
        tr("eMule Qt version: %1").arg(version.isEmpty() ? tr("unknown") : version),
        tr("Nick: %1").arg(text(QLatin1StringView("nick"))),
        tr("%1 files, %2").arg(argStr(number(QLatin1StringView("files"))),
                               argStr(formatByteSize(number(QLatin1StringView("bytes"))))),
        tr("Contains: %1").arg(parts.join(QStringLiteral(", "))),
    };
    QStringList warnings;
    if (info.value(QLatin1StringView("newer")).toBool())
        warnings += tr("It was made by a newer version than the core's: settings this version does not know are lost.");
    if (const auto failed = number(QLatin1StringView("failed")); failed > 0)
        warnings += tr("It is incomplete: %1 files could not be copied when it was made.").arg(failed);
    QStringList missing;
    for (const QCborValue& m : info.value(QLatin1StringView("missing")).toArray())
        missing.append(QDir::toNativeSeparators(m.toString()));
    if (!missing.isEmpty())
        warnings += tr("Incoming or temp folders of this backup are not there now: %1")
                        .arg(missing.join(QStringLiteral(", ")));
    if (!warnings.isEmpty())
        lines << QString() << tr("Warning:") << warnings;
    lines << QString()
          << tr("The core restarts with this config. Everything since the backup (settings, credits, lists) goes "
                "back to how it was. The current config is kept in a restore-backup folder inside the config "
                "folder. Files in the incoming and temp folders are not touched, and the connection to the core "
                "stays as it is set now.");

    // Not exec(): this is an IPC reply (AsyncMessageBox.h)
    auto* box = new QMessageBox(warnings.isEmpty() ? QMessageBox::Question : QMessageBox::Warning,
                                tr("Restore Config"), lines.join(u'\n'), QMessageBox::Cancel, this);
    box->setTextFormat(Qt::PlainText);
    auto* restore = box->addButton(tr("Restore"), QMessageBox::AcceptRole);
    box->setDefaultButton(QMessageBox::Cancel);
    box->setAttribute(Qt::WA_DeleteOnClose);
    connect(restore, &QAbstractButton::clicked, this, [this, folder] { requestConfigRestore(folder); });
    ModalHost::open(box);
}

void MainWindow::requestConfigRestore(const QString& folder)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        AsyncMessageBox::warning(this, tr("Restore Config"), tr("Not connected to the core."));
        return;
    }
    StatusBarNotifier::post(tr("Copying the config backup, then the core restarts..."));
    Ipc::IpcMessage req(Ipc::IpcMsgType::RestoreConfig);
    req.append(folder);
    m_ipc->sendRequest(std::move(req), [self = QPointer<MainWindow>(this)](const Ipc::IpcMessage& resp) {
        if (!self || !resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            AsyncMessageBox::warning(self, tr("Restore Config"),
                                     tr("Nothing was restored: %1").arg(resp.fieldString(1)));
            return;
        }
        // One folder for both: the restored uistate.yml and searches are for the next GUI start
        const QString coreDir = resp.fieldMap(1).value(QStringLiteral("configDir")).toString();
        if (self->m_ipc->isLocalConnection() && AppConfig::sameDir(coreDir, AppConfig::configDir())) {
            theUiState.setSavesHeld(true);
            BackgroundFileWriter::instance().flush();   // queued ones before the core swaps the files
        }
        connect(self->m_ipc, &IpcClient::connected, self, &MainWindow::showRestoreResult,
                static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::SingleShotConnection));
    });
}

void MainWindow::showRestoreResult()
{
    if (!m_ipc)
        return;
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetRestoreResult),
                       [self = QPointer<MainWindow>(this)](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        const QCborMap m = resp.fieldMap(1);
        const QString error = m.value(QStringLiteral("error")).toString();
        const QString undo = QDir::toNativeSeparators(m.value(QStringLiteral("undoFolder")).toString());
        if (!resp.isValid() || !resp.fieldBool(0) || !m.value(QStringLiteral("done")).toBool() || !error.isEmpty()) {
            theUiState.setSavesHeld(false);
            QString text = tr("The config was not restored: %1")
                               .arg(error.isEmpty() ? tr("see the log of the core") : error);
            if (!undo.isEmpty())
                text += u'\n' + tr("Some files of the previous config are still in %1").arg(undo);
            AsyncMessageBox::warning(self, tr("Restore Config"), text);
            return;
        }
        QString text = tr("Config restored, %1 files.").arg(m.value(QStringLiteral("files")).toInteger())
                       + QStringLiteral("\n\n")
                       + tr("The previous config is in\n%1\nRestore that folder to undo this, or delete it once "
                            "all is well.").arg(undo);
        if (theUiState.savesHeld())
            text += QStringLiteral("\n\n") + tr("Restart eMule Qt to load the restored window layout. Layout "
                                                 "changes until then are not saved.");
        AsyncMessageBox::information(self, tr("Restore Config"), text);
    });
}

void MainWindow::onPasteLinks()
{
    PasteLinksDialog dlg(m_ipc, m_transferPanel ? m_transferPanel->categoryNames() : QStringList(),
                         m_transferPanel ? m_transferPanel->newCategoryFn() : nullptr, this);
    dlg.exec();
}

void MainWindow::onSchedulerToggle()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    const bool newVal = !thePrefs.schedulerEnabled();
    thePrefs.setSchedulerEnabled(newVal);

    Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
    req.append(QStringLiteral("schedulerEnabled"));
    req.append(newVal);
    m_ipc->sendRequest(std::move(req));
}

void MainWindow::onSubmitBugReport()
{
    // a hidden Statistics tab doesn't poll: fetch now, the replies land before Submit
    QPointer<StatisticsPanel> stats = m_statsPanel;
    if (stats)
        stats->refreshTree();
    // Network Information page, extended view, no VPN pitch; the reply lands before Submit
    auto netInfo = std::make_shared<QString>();
    if (m_ipc && m_ipc->isConnected()) {
        m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetNetworkInfo),
                           [netInfo](const Ipc::IpcMessage& resp) {
            if (resp.isValid())
                *netInfo = RichTextCopy::plainText(NetworkInfoDialog::infoHtml(resp.fieldMap(1), true, false));
        });
        m_ipc->fetchAllLogs();   // tabs not on screen hold no new lines
    }
    BugReportDialog dlg(m_serverPanel->logWidget(), m_ipc ? m_ipc->coreVersion() : QString(),
                        [stats] { return stats ? stats->treeText(false) : QString(); },
                        [netInfo] { return *netInfo; }, this);
    dlg.exec();
}

// ---------------------------------------------------------------------------
// Tray icon / MiniMule
// ---------------------------------------------------------------------------

void MainWindow::onTrayIconClicked(QSystemTrayIcon::ActivationReason reason)
{
    if (reason == QSystemTrayIcon::Context) {
        if (m_trayMenu && !m_trayIcon->contextMenu()) {
            m_trayMenu->updateState(m_ed2kConnected, m_kadRunning,
                                    m_ipc && m_ipc->isConnected());
            m_trayMenu->popup(QCursor::pos());
        }
        return;
    }

    if (reason == QSystemTrayIcon::DoubleClick) {
        // Double-click: restore the main window; the 1st click opened MiniMule
#ifdef Q_OS_WIN
        if (m_miniMule)
            m_miniMule->hide();
#endif
        restoreWindow();
        return;
    }

#ifdef Q_OS_WIN
    if (reason == QSystemTrayIcon::Trigger) {
        if (!thePrefs.enableMiniMule())
            return;

        // Create MiniMule lazily on first use
        if (!m_miniMule) {
            // No parent window: an owned window is hidden by Windows together with a
            // minimized owner and shown again with it, behind Qt's back.
            m_miniMule = new MiniMuleWidget(m_trayIcon);
            connect(m_miniMule, &MiniMuleWidget::restoreRequested, this, [this]() {
                m_miniMule->hide();
                restoreWindow();
            });
            connect(m_miniMule, &MiniMuleWidget::openIncomingRequested,
                    this, &MainWindow::onOpenIncomingFolder);
            connect(m_miniMule, &MiniMuleWidget::optionsRequested,
                    this, [this] { showOptionsFromOutside(); });
        }

        // Toggle: hide if already visible, otherwise show
        if (m_miniMule->isVisible()) {
            m_miniMule->hide();
        } else {
            const bool connected = m_ed2kConnected || m_kadConnected;
            m_miniMule->updateStats(connected, m_cachedUpKBs, m_cachedDownKBs,
                                    m_cachedCompleted, m_cachedFreeBytes);
            m_miniMule->showNearTray();
        }
    }
#elif defined(Q_OS_LINUX)
    // StatusNotifierItem never reports DoubleClick, only Activate -> Trigger, so a
    // single click restores (issue #38). XEmbed sends Trigger before DoubleClick.
    if (reason == QSystemTrayIcon::Trigger)
        restoreWindow();
#else
    Q_UNUSED(reason)
#endif
}

void MainWindow::updateTaskbarProgress(qint64 totalSize, qint64 totalDone,
                                       qint64 transferring, qint64 errors)
{
    m_taskbarProgress->update(computeTaskbarProgress(totalSize, totalDone, transferring, errors));
}

void MainWindow::clearTaskbarProgress()
{
    m_taskbarProgress->clear();
}

void MainWindow::setSaveFolderSpace(const QCborMap& space)
{
    if (space == m_saveFolderSpace)
        return;
    m_saveFolderSpace = space;
    updateFreeSpaceLabel();
}

void MainWindow::updateMiniMule(int completedCount, qint64 freeBytes)
{
    m_cachedCompleted = completedCount;
    m_cachedFreeBytes = freeBytes;

#ifdef Q_OS_WIN
    if (m_miniMule && m_miniMule->isVisible()) {
        const bool connected = m_ed2kConnected || m_kadConnected;
        m_miniMule->updateStats(connected, m_cachedUpKBs, m_cachedDownKBs,
                                m_cachedCompleted, m_cachedFreeBytes);
    }
#endif
}

// ---------------------------------------------------------------------------
// Private setup helpers
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Toolbar button metadata
//
// kAllButtons, kDefaultToolbarOrder and findButtonDef live in app/ToolbarButtons.h,
// shared with ToolbarCustomizeDialog so the two cannot drift.
// ---------------------------------------------------------------------------

void MainWindow::rebuildToolbar()
{
    // Create toolbar on first call; clear on subsequent calls
    if (!m_toolbar) {
        m_toolbar = addToolBar(tr("Main"));
        m_toolbar->setObjectName(QStringLiteral("MainToolbar"));
        m_toolbar->setMovable(false);
        m_toolbar->setIconSize(QSize(32, 32));
        m_toolbar->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(m_toolbar, &QToolBar::customContextMenuRequested,
                this, &MainWindow::onToolbarContextMenu);
        m_toolbarSizer = new ToolbarButtonSizer(m_toolbar);
    } else {
        m_toolbar->clear();
    }

    m_toolbarActions.clear();
    m_connectAction = nullptr;

    // Recreate tab group
    delete m_tabGroup;
    m_tabGroup = new QActionGroup(this);
    m_tabGroup->setExclusive(true);
    connect(m_tabGroup, &QActionGroup::triggered, this, &MainWindow::onToolbarAction);

    // Determine button order
    const QList<int>& savedOrder = theUiState.toolbarButtonOrder();
    const QList<int>& order = savedOrder.isEmpty() ? kDefaultToolbarOrder : savedOrder;

    // Apply button style
    m_toolbar->setToolButtonStyle(
        static_cast<Qt::ToolButtonStyle>(theUiState.toolbarButtonStyle()));

    // A strip that cannot be read leaves the tiles empty: built-in icons, as in MFC
    const QString& skinPath = theUiState.toolbarSkinPath();
    if (skinPath.isEmpty())
        clearToolbarSkin();
    else
        loadToolbarSkin(skinPath);
    applyToolbarBackground();

#ifdef Q_OS_MACOS
    int pageKey = 0;   // Cmd+1..9: panel buttons in toolbar order
#endif
    for (int rawId : order) {
        auto id = static_cast<ToolbarButtonId>(rawId);

        if (id == ToolbarButtonId::Separator) {
            m_toolbar->addSeparator();
            continue;
        }

        const auto* def = findButtonDef(id);
        if (!def)
            continue;

        const QIcon icon = toolbarIcon(tileForButton(id), *def);
        auto* action = m_toolbar->addAction(icon, tr(def->label));
        action->setProperty("baseIcon", icon);   // the icon without the unread badge
        m_toolbarActions[id] = action;
        // MFC's toolbar & mnemonics (Alt+T Transfers, ...); hidden button = key off.
        // Not on macOS: Option+letter types text there (Option+L is @ on German layouts)
#ifndef Q_OS_MACOS
        const QKeySequence mnemonic(Qt::ALT | Qt::Key(def->mnemonic));
        action->setProperty("mnemonicKeys", mnemonic);
        if (id != ToolbarButtonId::Tools)
            action->setShortcut(mnemonic);
#else
        // Mac apps switch views with Cmd+digit; hidden button = key off
        if (def->tabIndex >= 0 && pageKey < 9) {
            const QKeySequence keys(Qt::CTRL | Qt::Key(Qt::Key_1 + pageKey++));
            action->setProperty("mnemonicKeys", keys);
            action->setShortcut(keys);
        }
#endif

        if (def->tabIndex >= 0) {
            // Tab button
            action->setCheckable(true);
            action->setData(def->tabIndex);
            m_tabGroup->addAction(action);
            if (def->tabIndex == m_pages->currentIndex())
                action->setChecked(true);
        } else if (id == ToolbarButtonId::Connect) {
            m_connectAction = action;
            connect(action, &QAction::triggered, this, &MainWindow::onConnectToggle);
        } else if (id == ToolbarButtonId::Options) {
            connect(action, &QAction::triggered, this, &MainWindow::onOptionsClicked);
        } else if (id == ToolbarButtonId::Tools) {
            if (!m_toolsMenu) {
                m_toolsMenu = new QMenu(this);
                connect(m_toolsMenu, &QMenu::aboutToShow, this, &MainWindow::buildToolsMenu);
            }
            if (auto* toolsBtn = qobject_cast<QToolButton*>(
                    m_toolbar->widgetForAction(action))) {
                toolsBtn->setMenu(m_toolsMenu);
                toolsBtn->setPopupMode(QToolButton::InstantPopup);
                // the action itself never fires on a menu button: open the menu
                if (const auto keys = action->property("mnemonicKeys").value<QKeySequence>(); !keys.isEmpty())
                    connect(new QShortcut(keys, toolsBtn), &QShortcut::activated, toolsBtn, &QToolButton::showMenu);
            }
        } else if (id == ToolbarButtonId::Help) {
            connect(action, &QAction::triggered, this, [] {
                QDesktopServices::openUrl(QUrl(QStringLiteral("https://emule-qt.org")));
            });
        } else if (id == ToolbarButtonId::DownloadsFolder) {
            connect(action, &QAction::triggered, this, &MainWindow::onOpenIncomingFolder);
        }
    }

    // Update Connect button state
    if (m_connectAction)
        updateConnectButton();

    // Speed graph (right-aligned in toolbar)
    if (thePrefs.showSpeedGraph()) {
        auto* spacer = new QWidget;
        spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        m_toolbar->addWidget(spacer);

        m_speedGraph = new SpeedGraph(m_toolbar);
        m_speedGraph->setTimeRangeMinutes(
            static_cast<int>(thePrefs.speedGraphTimeRangeMin()));
        m_toolbar->addWidget(m_speedGraph);

        // A rebuilt toolbar carries a brand new, empty widget, so the next poll has
        // to refetch the whole window rather than continue from where the old one
        // left off.
        m_speedSeq = 0;
        m_speedEpoch = 0;

        // Only while the graph is on screen: the core keeps the samples, m_speedSeq gets
        // them all on show. Tray and dock take their rates from the stats push.
        auto* poller = new PanelPoller(m_speedGraph, [this] { pollSpeedHistory(); });
        poller->setInterval(1000);   // core samples once a second
        poller->setEnabled(true);
    } else {
        m_speedGraph = nullptr;
    }

    applyFeatureTabs();
    applyToolbarBadges();
    applyToolbarKeyTips();
    m_toolbarSizer->update();   // style may have changed: no layout request then
}

void MainWindow::loadToolbarSkin(const QString& path)
{
    // runs on every rebuild: read and report a strip once
    if (path == m_toolbarSkin.stripPath())
        return;
    if (!m_toolbarSkin.loadStrip(path)) {
        logWarning(QStringLiteral("Toolbar bitmap %1 is not a strip of %2 or more square tiles, "
                                  "using the default icons").arg(argStr(path), argStr(kOfficialToolbarTiles)));
    }
}

void MainWindow::clearToolbarSkin()
{
    m_toolbarSkin.clearStrip();
}

QIcon MainWindow::toolbarIcon(std::optional<ToolbarTile> tile, const ToolbarButtonDef& def) const
{
    // strip > skin profile > built-in, as CTempIconLoader under a skin profile in MFC
    if (tile) {
        if (QIcon skinned = m_toolbarSkin.icon(*tile, m_skinEngine); !skinned.isNull())
            return skinned;
    }
    if (thePrefs.useOriginalIcons())
        return skinIcon(QStringLiteral(":/icons/") + QLatin1String(def.iconResource));
    return style()->standardIcon(def.fallback);
}

void MainWindow::applyToolbarBackground()
{
    // MFC CMuleToolbarCtrl::UpdateBackground: the profile's MainToolBarBk, tiled.
    // A style sheet, as QMacStyle paints its own toolbar gradient over the palette.
    QString path = m_skinEngine.bitmapPath(QStringLiteral("MainToolBarBk"));
    if (path.isEmpty()) {
        m_toolbar->setStyleSheet(QString{});
        return;
    }
    path.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    m_toolbar->setStyleSheet(
        QStringLiteral("QToolBar#MainToolbar { background-image: url(\"%1\"); border: none; }")
            .arg(path));
}

void MainWindow::onToolbarContextMenu(const QPoint& pos)
{
    QMenu menu(this);

    menu.addAction(skinIcon(QStringLiteral(":/icons/Display.ico")), tr("Browse Skins..."),
                   this, &MainWindow::openSkinBrowser);
    menu.addSeparator();

    // --- Toolbar Skins submenu ---
    auto* skinsMenu = menu.addMenu(tr("Toolbar Skins"));

    skinsMenu->addAction(tr("Select Toolbar Bitmap..."), this, [this]() {
        const QString path = FileDialogs::openFile(
            this, QStringLiteral("toolbarBitmap"), tr("Select Toolbar Bitmap"),
            tr("Images (*.bmp *.png *.jpg);;All Files (*)"), {}, skinsDir());
        if (path.isEmpty())
            return;
        theUiState.setToolbarSkinPath(path);
        clearToolbarSkin();
        rebuildToolbar();
    });

    skinsMenu->addAction(tr("Select Toolbar Bitmap Directory..."), this, [this]() {
        const QString dir = FileDialogs::folder(
            this, QStringLiteral("toolbarBitmapFolder"), tr("Select Toolbar Bitmap Directory"));
        if (dir.isEmpty())
            return;
        // Look for first BMP/PNG in directory
        QDir d(dir);
        const QStringList filters{QStringLiteral("*.bmp"), QStringLiteral("*.png")};
        const QStringList files = d.entryList(filters, QDir::Files, QDir::Name);
        if (!files.isEmpty()) {
            const QString path = d.filePath(files.first());
            theUiState.setToolbarSkinPath(path);
            clearToolbarSkin();
            rebuildToolbar();
        }
    });

    skinsMenu->addSeparator();

    auto* defaultAction = skinsMenu->addAction(tr("Default"), this, [this]() {
        theUiState.setToolbarSkinPath(QString{});
        clearToolbarSkin();
        rebuildToolbar();
    });
    defaultAction->setCheckable(true);
    defaultAction->setChecked(theUiState.toolbarSkinPath().isEmpty());

    // Scan skins directory for *.eMuleToolbar.kad02.{bmp,png,gif} files
    const QString skDir = skinsDir();
    if (!skDir.isEmpty()) {
        const QStringList bmpFiles = skinFilesIn(skDir,
            {QStringLiteral("*.eMuleToolbar.kad02.bmp"),
             QStringLiteral("*.eMuleToolbar.kad02.gif"),
             QStringLiteral("*.eMuleToolbar.kad02.png")});
        for (const QString& fullPath : bmpFiles) {
            QString displayName = QFileInfo(fullPath).fileName();
            const auto idx = displayName.indexOf(
                QStringLiteral(".eMuleToolbar.kad02."), 0, Qt::CaseInsensitive);
            if (idx > 0)
                displayName.truncate(idx);

            auto* act = skinsMenu->addAction(displayName, this, [this, fullPath]() {
                theUiState.setToolbarSkinPath(fullPath);
                clearToolbarSkin();
                rebuildToolbar();
            });
            act->setCheckable(true);
            act->setChecked(theUiState.toolbarSkinPath() == fullPath);
        }
    }

    // --- Skin Profiles submenu ---
    auto* profilesMenu = menu.addMenu(tr("Skin Profiles"));
    profilesMenu->menuAction()->setVisible(thePrefs.showExtControls());   // advanced mode only

    profilesMenu->addAction(tr("Select Skin File..."), this, [this]() {
        const QString path = FileDialogs::openFile(
            this, QStringLiteral("skinProfile"), tr("Select Skin Profile"),
            tr("Skin Files (*.eMuleSkin.ini);;All Files (*)"), {}, skinsDir());
        if (!path.isEmpty())
            applySkinProfile(path);
    });

    profilesMenu->addAction(tr("Select Skin Directory..."), this, [this]() {
        const QString dir = FileDialogs::folder(this, QStringLiteral("skinProfileFolder"), tr("Select Skin Directory"));
        if (dir.isEmpty())
            return;
        QDir d(dir);
        const QStringList iniFiles = d.entryList(
            {QStringLiteral("*.eMuleSkin.ini")}, QDir::Files, QDir::Name);
        if (!iniFiles.isEmpty())
            applySkinProfile(d.filePath(iniFiles.first()));
    });

    profilesMenu->addSeparator();

    auto* defaultProfile = profilesMenu->addAction(tr("Default"), this, [this]() {
        applySkinProfile(QString{});
    });
    defaultProfile->setCheckable(true);
    defaultProfile->setChecked(theUiState.skinProfilePath().isEmpty());

    // Scan skins directory for *.eMuleSkin.ini files
    if (!skDir.isEmpty()) {
        const QStringList iniFiles = skinFilesIn(skDir, {QStringLiteral("*.eMuleSkin.ini")});
        for (const QString& fullPath : iniFiles) {
            QString displayName = QFileInfo(fullPath).fileName();
            const auto idx = displayName.indexOf(
                QStringLiteral(".eMuleSkin.ini"), 0, Qt::CaseInsensitive);
            if (idx > 0)
                displayName.truncate(idx);

            auto* act = profilesMenu->addAction(displayName, this, [this, fullPath]() {
                applySkinProfile(fullPath);
            });
            act->setCheckable(true);
            act->setChecked(theUiState.skinProfilePath() == fullPath);
        }
    }

    // --- Text Label Options submenu ---
    auto* textMenu = menu.addMenu(tr("Text Label Options"));

    struct StyleOption {
        const char* label;
        Qt::ToolButtonStyle style;
    };
    static constexpr StyleOption kStyles[] = {
        {QT_TR_NOOP("Icon Only"),        Qt::ToolButtonIconOnly},
        {QT_TR_NOOP("Text Only"),        Qt::ToolButtonTextOnly},
        {QT_TR_NOOP("Text Beside Icon"), Qt::ToolButtonTextBesideIcon},
        {QT_TR_NOOP("Text Under Icon"),  Qt::ToolButtonTextUnderIcon},
    };

    const auto currentStyle = static_cast<Qt::ToolButtonStyle>(theUiState.toolbarButtonStyle());
    for (const auto& [label, style] : kStyles) {
        auto* act = textMenu->addAction(tr(label), this, [this, style]() {
            theUiState.setToolbarButtonStyle(static_cast<int>(style));
            m_toolbar->setToolButtonStyle(style);
        });
        act->setCheckable(true);
        act->setChecked(style == currentStyle);
    }

    // --- Customize Toolbar ---
    menu.addAction(tr("Customize Toolbar..."), this, [this]() {
        // Build current order as ToolbarButtonId list
        const QList<int>& savedOrder = theUiState.toolbarButtonOrder();
        const QList<int>& orderInts = savedOrder.isEmpty() ? kDefaultToolbarOrder : savedOrder;

        // Ids this build lacks (Torrents without BitTorrent) would list as "Unknown"
        QList<ToolbarButtonId> currentOrder;
        for (int id : orderInts) {
            const auto button = static_cast<ToolbarButtonId>(id);
            if (button == ToolbarButtonId::Separator || findButtonDef(button))
                currentOrder.append(button);
        }

        ToolbarCustomizeDialog dlg(currentOrder, this);
        connect(&dlg, &ToolbarCustomizeDialog::orderChanged,
                this, [this](const QList<ToolbarButtonId>& newOrder) {
            QList<int> intOrder;
            for (auto id : newOrder)
                intOrder.append(static_cast<int>(id));
            theUiState.setToolbarButtonOrder(intOrder);
            rebuildToolbar();
        });
        dlg.exec();
    });

    menu.exec(m_toolbar->mapToGlobal(pos));
}

void MainWindow::updateConnectButton()
{
    if (m_transferPanel) {
        const ConnectButtonState state = connectButtonState();
        // names what a click acts on, as toggleNetworks()
        const bool connects = state == ConnectButtonState::Connect;
        const bool ed2kOff = thePrefs.disableEd2k();
        QStringList networks;
        if (connects ? thePrefs.networkED2K() && !ed2kOff : m_ed2kConnected || m_ed2kConnecting)
            networks << QStringLiteral("eD2K");
        if (connects ? thePrefs.kadEnabled() && !ed2kOff : m_kadRunning)
            networks << QStringLiteral("Kad");
        if (connects ? thePrefs.ed3kEnabled() : m_ed3kRunning)
            networks << QStringLiteral("ed3k");
        m_transferPanel->setNetworksState(state == ConnectButtonState::Disconnect,
                                          state == ConnectButtonState::Cancel, networks);
    }
    // Connect can be removed via Customize Toolbar (#93)
    if (!m_connectAction) {
        updateTrayIcon();
        return;
    }

    const bool useOriginal = thePrefs.useOriginalIcons();
    QIcon icon;
    switch (connectButtonState()) {
    case ConnectButtonState::Disconnect:
        m_connectAction->setText(tr("Disconnect"));
        icon = m_toolbarSkin.icon(ToolbarTile::Disconnect, m_skinEngine);
        if (icon.isNull()) {
            icon = useOriginal ? skinIcon(QStringLiteral(":/icons/ConnectDrop.ico"))
                               : style()->standardIcon(QStyle::SP_MediaStop);
        }
        break;
    case ConnectButtonState::Cancel:
        m_connectAction->setText(tr("Cancel"));
        icon = m_toolbarSkin.icon(ToolbarTile::StopConnecting, m_skinEngine);
        if (icon.isNull()) {
            icon = useOriginal ? skinIcon(QStringLiteral(":/icons/ConnectStop.ico"))
                               : style()->standardIcon(QStyle::SP_BrowserStop);
        }
        break;
    case ConnectButtonState::Connect:
        m_connectAction->setText(tr("Connect"));
        icon = m_toolbarSkin.icon(ToolbarTile::Connect, m_skinEngine);
        if (icon.isNull()) {
            icon = useOriginal ? skinIcon(QStringLiteral(":/icons/ConnectDo.ico"))
                               : style()->standardIcon(QStyle::SP_MediaPlay);
        }
        break;
    }
    m_connectAction->setIcon(icon);

    updateTrayIcon();
}

MainWindow::ConnectButtonState MainWindow::connectButtonState() const
{
    if (m_ed2kConnected || m_kadConnected || m_ed3kConnected)
        return ConnectButtonState::Disconnect;
    if (m_ed2kConnecting || m_kadRunning || m_ed3kRunning)
        return ConnectButtonState::Cancel;
    return ConnectButtonState::Connect;
}

bool MainWindow::trayInUse() const
{
    return m_trayIcon && thePrefs.showTrayIcon();
}

void MainWindow::applyTrayIconVisibility()
{
    if (!m_trayIcon || m_trayIcon->isVisible() == thePrefs.showTrayIcon())
        return;
    m_trayIcon->setVisible(thePrefs.showTrayIcon());
    if (thePrefs.showTrayIcon()) {
        updateTrayIcon(/*force*/ true);   // some hosts drop the picture while hidden
        return;
    }
#ifdef Q_OS_WIN
    if (m_miniMule)
        m_miniMule->hide();
#endif
    // no way back in without the icon
    if (!isVisible())
        restoreWindow();
}

QColor MainWindow::trayMeterColor() const
{
    // MFC probes the taskbar's brightness once at startup and stores white or black in
    // stats colour 11, unless the user picked one (srchybrid/EmuleDlg.cpp:3786-3797).
    // The colour scheme is the portable version of that question.
    if (const QColor chosen = theUiState.statsColor(11); chosen.isValid())
        return chosen;

    return isDarkScheme()
        ? QColor(Qt::white)
        : QColor(Qt::black);
}

void MainWindow::updateTrayIcon(bool force)
{
    const bool connected = m_ed2kConnected || m_kadConnected;
    const bool lowId = (m_ed2kConnected && m_ed2kFirewalled)
                    || (m_kadConnected && m_kadFirewalled);

    const bool xmas = xmasHatOn();   // checked on every rate tick, so it goes at New Year

    // dock/taskbar donkey droops its ears while LowID
    const int dockState = int(lowId) | int(xmas) << 1;
    if (force || m_dockState != dockState) {
        m_dockState = dockState;
        QApplication::setWindowIcon(appIcon(lowId, xmas));
        if (m_taskbarProgress)
            m_taskbarProgress->reinitialize();   // macOS paints the bar onto this icon
    }

    if (!m_trayIcon)
        return;

    // Base icon: the same three states the icon has always had.
    const QString iconPath = trayIconPath(connected, lowId, xmas);

    // Download rate against the configured capacity, exactly MFC's arithmetic
    // (srchybrid/EmuleDlg.cpp:1131). A zero capacity would divide by zero, and it is a
    // legal value in preferences.yml, so it means "no bar" rather than "full bar".
    const auto capacity = static_cast<int>(thePrefs.maxGraphDownloadRate());
    const int percent = capacity > 0
        ? std::min(100, static_cast<int>(std::ceil(m_cachedDownKBs * 100.0 / capacity)))
        : 0;

    const int level = TrayMeterIcon::levelForPercent(percent);
    const QColor barColor = trayMeterColor();

    // Regenerating an icon that would look identical is pure waste — and on Linux each
    // setIcon() crosses DBus, at one update per second. MFC skips the same way with its
    // icon cookie (srchybrid/EmuleDlg.cpp:2025-2031).
    if (!force && level == m_trayMeterLevel && iconPath == m_trayIconPath
        && barColor == m_trayMeterColor) {
        return;
    }
    m_trayMeterLevel = level;
    m_trayIconPath = iconPath;
    m_trayMeterColor = barColor;

    QIcon base = skinIcon(iconPath);
    if (base.pixmap(16, 16).isNull())
        base = appIcon(lowId, xmas);   // .ico unreadable (qico plugin missing): no blank slot
    m_trayIcon->setIcon(QIcon(TrayMeterIcon::render(base, percent, barColor)));
}

void MainWindow::showNetworkInfo()
{
    NetworkInfoDialog dlg(m_ipc, this);
    // queued: an in-app link closes the dialog first
    connect(&dlg, &NetworkInfoDialog::linkActivated, this, &MainWindow::linkActivated, Qt::QueuedConnection);
    dlg.exec();
}

void MainWindow::showEd3kNetworkInfo()
{
    NetworkInfoDialog dlg(m_ipc, this, QString::fromLatin1(NetworkInfoDialog::kEd3kAnchor));
    // queued: an in-app link closes the dialog first
    connect(&dlg, &NetworkInfoDialog::linkActivated, this, &MainWindow::linkActivated, Qt::QueuedConnection);
    dlg.exec();
}

void MainWindow::setupStatusBar()
{
    auto* sb = statusBar();

    m_statusMsg = new QLabel(this);
    m_statusMsg->installEventFilter(this);
    // Clipped, as MFC's pane: sized to its text, a long log line widened the window
    m_statusMsg->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    // ...but never squeezed to nothing by the panes on the right: ~25 chars always show
    m_statusMsg->setMinimumWidth(m_statusMsg->fontMetrics().averageCharWidth() * 25);
    sb->addWidget(m_statusMsg, 1);
    // hidden, not just emptied: the panes get its minimum width too
    m_statusMsgExpiry = new QTimer(this);
    m_statusMsgExpiry->setSingleShot(true);
    connect(m_statusMsgExpiry, &QTimer::timeout, m_statusMsg, &QWidget::hide);
    setStatusMessage(tr("Ready"));

    // Free space of the current window's save folder (#165, as qBittorrent's)
    m_statusFreeSpaceWidget = addStatusPane(QStringLiteral(":/icons/HardDisk.ico"), m_statusFreeSpace);
    m_statusFreeSpaceWidget->hide();
    m_statusFreeSpaceWidget->installEventFilter(this);
    connect(m_pages, &QStackedWidget::currentChanged, this, &MainWindow::updateFreeSpaceLabel);

    // Session totals of all networks (#223, as qBittorrent's status bar)
    m_statusSessionTotalsWidget = addStatusPane(QStringLiteral(":/icons/TransferUpDown.ico"), m_statusSessionTotals);
    m_statusSessionTotalsWidget->hide();

    // Users/Files indicator with green person icon (matching MFC status bar)
    m_statusUsersWidget = addStatusPane(QStringLiteral(":/icons/User.ico"), m_statusUsersLabel);
    m_statusUsersLabel->setText(tr("Users: 0 | Files: 0"));
    m_statusUsersWidget->installEventFilter(this);

    // Up/Down speed indicator: one combined arrow icon, red = idle, green = active
    // (MFC SBarUpDown + ShowTransferStateIcon)
    m_statusUpDownWidget = new QWidget(this);
    auto* udLayout = new QHBoxLayout(m_statusUpDownWidget);
    udLayout->setContentsMargins(0, 0, 0, 0);
    udLayout->setSpacing(2);

    m_statusUpDownIcon = new QLabel;
    m_statusUpDownIcon->setFixedSize(16, 16);
    m_statusUpDownIcon->setScaledContents(true);
    udLayout->addWidget(m_statusUpDownIcon);
    updateTransferStateIcon(false, false);

    m_statusUpLabel = new QLabel(tr("Up: %1").arg(formatByteRate(0)));
    shrinkableStatusLabel(m_statusUpLabel);
    udLayout->addWidget(m_statusUpLabel);

    udLayout->addWidget(new QLabel(QStringLiteral("|")));

    m_statusDownLabel = new QLabel(tr("Down: %1").arg(formatByteRate(0)));
    shrinkableStatusLabel(m_statusDownLabel);
    udLayout->addWidget(m_statusDownLabel);

    m_statusUpDownWidget->installEventFilter(this);
    sb->addPermanentWidget(m_statusUpDownWidget);

    // Core attached (stops with the GUI) or detached (keeps running), #106
    m_statusAttach = new QLabel(this);
    m_statusAttach->setFixedSize(16, 16);
    m_statusAttach->installEventFilter(this);
    sb->addPermanentWidget(m_statusAttach);
    connect(&CoreAttachment::instance(), &CoreAttachment::changed,
            this, &MainWindow::updateAttachIndicator);
    updateAttachIndicator();

    // Core not connected: double-click brings the connect dialog back (the problem
    // box closes on Open Log, and then nothing offered a reconnect)
    m_statusReconnect = new QLabel(this);
    m_statusReconnect->setFixedSize(16, 16);
    m_statusReconnect->setScaledContents(true);
    setSkinPixmap(m_statusReconnect, QStringLiteral(":/icons/ConnectDo.ico"));
    m_statusReconnect->setToolTip(tr("Not connected to the core\nDouble-click to reconnect"));
    m_statusReconnect->installEventFilter(this);
    m_statusReconnect->hide();
    sb->addPermanentWidget(m_statusReconnect);

    // World icon with eD2K/Kad connection arrows
    m_connStatus = new ConnectionStatusWidget(this);
    m_connStatus->setFixedSize(16, 16);
    m_connStatus->setToolTip(tr("Double-click for Network Information"));
    connect(m_connStatus, &ConnectionStatusWidget::doubleClicked,
            this, &MainWindow::showNetworkInfo);
    sb->addPermanentWidget(m_connStatus);

    m_statusEd2k = new QLabel(QStringLiteral("eD2K"), this);
    m_statusEd2k->setToolTip(tr("eD2K: Disconnected"));
    m_statusEd2k->installEventFilter(this);
    m_statusEd2k->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);   // the info panes give way first
    sb->addPermanentWidget(m_statusEd2k);

    // ToDo: VpnPromo status bar entry hidden for now, maybe show it again later
    // (m_statusVpn stays null; setEd2kStatus skips it)
    // if constexpr (VpnPromo::kEnabled) {
    //     m_statusVpn = new QLabel(this);
    //     m_statusVpn->setTextFormat(Qt::RichText);
    //     m_statusVpn->setOpenExternalLinks(true);
    //     m_statusVpn->setTextInteractionFlags(Qt::LinksAccessibleByMouse);
    //     m_statusVpn->hide();
    //     sb->addPermanentWidget(m_statusVpn);
    // }

    m_statusKad = new QLabel(QStringLiteral("Kad"), this);
    m_statusKad->setToolTip(tr("Kad: Disconnected"));
    m_statusKad->installEventFilter(this);
    m_statusKad->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);   // the info panes give way first
    sb->addPermanentWidget(m_statusKad);

    // ed3k node: no MFC original; shown like Kad's while it runs
    m_statusEd3kIcon = new Ed3kStatusIcon(this);
    m_statusEd3kIcon->hide();
    connect(m_statusEd3kIcon, &Ed3kStatusIcon::doubleClicked, this, &MainWindow::showEd3kNetworkInfo);
    sb->addPermanentWidget(m_statusEd3kIcon);

    m_statusEd3k = new QLabel(this);
    m_statusEd3k->installEventFilter(this);
    m_statusEd3k->hide();
    m_statusEd3k->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    sb->addPermanentWidget(m_statusEd3k);

    // Speed limits, right of the networks: double-click for the tray menu's sliders
    m_statusSpeed = new QLabel(this);
    m_statusSpeed->setFixedSize(16, 16);
    m_statusSpeed->setScaledContents(true);
    setSkinPixmap(m_statusSpeed, QStringLiteral(":/icons/Speed.ico"));
    m_statusSpeed->installEventFilter(this);
    sb->addPermanentWidget(m_statusSpeed);
    updateSpeedLimitTip();

    // Upload SpeedSense (MFC SBarUSS): shown only while the option is on
    m_statusUss = new QLabel(this);
    m_statusUss->installEventFilter(this);
    m_statusUss->hide();
    sb->addPermanentWidget(m_statusUss);

    // Unread chat (MFC SBarChatMsg): empty until a message waits, then it blinks
    m_statusChat = new QLabel(this);
    m_statusChat->setFixedSize(16, 16);
    m_statusChat->setScaledContents(true);
    m_statusChat->installEventFilter(this);
    sb->addPermanentWidget(m_statusChat);
    // was: messageStateChanged → showChatState (friends only, always on); now any unread
    // chat, under the badge option, blinking as MFC (ChatSelector.cpp:93, 1.5 s)
    m_chatBlink = new QTimer(this);
    m_chatBlink->setInterval(1500);
    connect(m_chatBlink, &QTimer::timeout, this, [this] {
        m_chatBlinkOn = !m_chatBlinkOn;
        showChatState(m_chatBlinkOn ? 1 : 2);
    });
    connect(m_messagesPanel, &MessagesPanel::messageStateChanged, this,
            [this](int state) { setChatUnread(TabMessages, state != 0); });
    // a friend's message: the tray pop-up (main.cpp) plays its sound when it is on
    connect(m_messagesPanel, &MessagesPanel::unseenChatMessage, this, [this] {
        chatAttention(true, thePrefs.notifyOnChat() && thePrefs.notifySoundType() == 1);
    });
    connect(m_ircPanel, &IrcPanel::unreadChanged, this, [this](bool unread) { setChatUnread(TabIRC, unread); });
    connect(m_ircPanel, &IrcPanel::messageArrived, this, [this](bool mention) { chatAttention(mention); });

    // The texts clip in a narrow window instead of setting its minimum width (#271);
    // the network panes stay whole: full state where it fits, else the short name
    for (auto* label : sb->findChildren<QLabel*>()) {
        if (label == m_statusEd2k || label == m_statusKad || label == m_statusEd3k)
            continue;
        if (label->minimumWidth() == 0)
            label->setMinimumWidth(1);
    }
    m_ed2kPaneText = tr("eD2K: Disconnected");
    m_kadPaneText = tr("Kad: Disconnected");
    sb->installEventFilter(this);
    updateNetworkPaneTexts();
}

void MainWindow::requestEd3kStatus()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->sendPoll(this, Ipc::IpcMessage(Ipc::IpcMsgType::GetEd3kStatus), [this](const Ipc::IpcMessage& resp) {
        if (resp.isValid() && resp.fieldBool(0))
            setEd3kStatus(resp.fieldMap(1));
    });
}

void MainWindow::checkCreditsWatch()
{
    const bool shown = (m_transferPanel && m_transferPanel->creditsShown()) || (m_hosterPanel && m_hosterPanel->creditsShown());
    if (!shown || !m_ipc || !m_ipc->isConnected()) {
        m_creditsWatchSent.invalidate();
        return;
    }
    // the core keeps reading for 75 s after the last one
    if (m_creditsWatchSent.isValid() && m_creditsWatchSent.elapsed() < 30'000)
        return;
    m_creditsWatchSent.start();
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::WatchEd3kCredits));
}

void MainWindow::setupPages()
{
    m_pages = new QStackedWidget(this);
    // Each page sits in a scroll area (addPage()), so the pages' size hints no
    // longer set the window minimum: with large fonts that outgrew small screens
    // (bug report #7). No floor either, as MFC's dialog (#271).
    setCentralWidget(m_pages);

    // Tab 0: Kad
    m_kadPanel = new KadPanel(this);
    addPage(m_kadPanel);
    connect(m_kadPanel, &KadPanel::editEd3kSourcesRequested, this,
            [this] { showOptionsDialog(OptionsDialog::PageEd3kConnection); });

    // Tab 1: Servers
    m_serverPanel = new ServerPanel(this);
    addPage(m_serverPanel);

    // Tab 2: Transfers
    m_transferPanel = new TransferPanel(this);
    addPage(m_transferPanel);

    // Tab 3: Search
    m_searchPanel = new SearchPanel(this);
    addPage(m_searchPanel);
    connect(m_searchPanel, &SearchPanel::indexerOptionsRequested, this,
            [this] { showOptionsDialog(OptionsDialog::PageIndexers); });
    connect(m_searchPanel, &SearchPanel::ed3kFolderRequested, this,
            [this](const QString& root, qint64 size, const QString& name, int category) {
                auto ctx = ed3kFolderContext();
                ctx.category = category;
                ctx.taken = [name] { StatusBarNotifier::post(tr("ed3k folder added: %1").arg(name), 4000); };   // the search stays
                AddEd3kFolderDialog::openFound(ctx, root, size, name);
            });
    connect(m_searchPanel, &SearchPanel::feedOptionsRequested, this,
            [this] { showOptionsDialog(OptionsDialog::PageFeeds); });

    // "Search Keyword" / "Search File Name" / "Search Hash" from the Kad Incoming Searches lists → SearchPanel
    connect(m_kadPanel, &KadPanel::searchRequested, this,
            [this](const QString& expression, int method, const QString& targetKeyword) {
        m_searchPanel->startSearchFromExternal(expression, {}, method, {}, targetKeyword);
        switchToTab(TabSearch);
    });

    // Wire "Search Related Files" from TransferPanel → SearchPanel
    connect(m_transferPanel, &TransferPanel::searchRequested,
            this, [this](const QString& expression) {
        m_searchPanel->startSearchFromExternal(expression);
        switchToTab(TabSearch);
    });
    connect(m_transferPanel, &TransferPanel::relatedSearchRequested,
            this, [this](const QStringList& hashes, const QStringList& names) {
        m_searchPanel->startRelatedSearch(hashes, names);
        switchToTab(TabSearch);
    });

    connect(m_transferPanel, &TransferPanel::networkDetailsRequested, this, &MainWindow::showNetworkDetails);
    connect(m_transferPanel, &TransferPanel::networkPreviewRequested, this, &MainWindow::previewNetworkJob);
    connect(m_transferPanel, &TransferPanel::connectToggleRequested, this, [this] { toggleNetworks(false); });
    connect(m_transferPanel, &TransferPanel::connectionOptionsRequested, this,
            [this] { showOptionsDialog(OptionsDialog::PageConnection); });

    // Tab 4: Shared Files
    m_sharedFilesPanel = new SharedFilesPanel(this);
    addPage(m_sharedFilesPanel);

    // Wire "Search Author's Collections…" from SharedFilesPanel → SearchPanel
    connect(m_sharedFilesPanel, &SharedFilesPanel::searchRequested,
            this, [this](const QString& expression, const QString& fileType,
                         int method, const QString& title) {
        m_searchPanel->startSearchFromExternal(expression, fileType, method, title);
        switchToTab(TabSearch);
    });

    // Tab 5: Messages
    m_messagesPanel = new MessagesPanel(this);
    addPage(m_messagesPanel);

    // "Send Message" in the client lists opens a chat session (MFC StartSession)
    connect(m_transferPanel, &TransferPanel::chatRequested,
            this, [this](const QString& userHash, const QString& userName) {
        m_messagesPanel->startSession(userHash, userName);
        switchToTab(TabMessages);
    });

    // Tab 6: IRC
    m_ircPanel = new IrcPanel(this);
    connect(m_ircPanel, &IrcPanel::ircConnectionChanged,
            m_sharedFilesPanel, &SharedFilesPanel::setIrcConnected);
    connect(m_sharedFilesPanel, &SharedFilesPanel::ircSendLinkChosen,
            m_ircPanel, &IrcPanel::setSendLink);
    connect(m_ircPanel, &IrcPanel::ed3kRoomJoined, this, [this] { switchToTab(TabIRC); });
    // room.md §6: a room's download list only into its add dialog, nothing started
    connect(m_ircPanel, &IrcPanel::roomFileOpened, this, [this](const QString& name, const QByteArray& bytes) {
        switch (MediaSniff::fileKind(bytes, name)) {
        case MediaSniff::FileKind::Nzb:
            if (!requireUsenet())
                return;
            switchToTab(TabUsenet);
            m_usenetPanel->promptAddNzbData(name, bytes);
            return;
        case MediaSniff::FileKind::Dlc:
#ifdef EMULE_HAVE_HOSTER_JD
            if (m_hosterPanel && requireHoster()) {
                switchToTab(TabHoster);
                m_hosterPanel->openContainerData(name, bytes);
            }
#else
            QMessageBox::information(this, tr("Open DLC"), tr("Built without the hoster resolver, cannot open %1.").arg(name));
#endif
            return;
        case MediaSniff::FileKind::Torrent:
#ifdef EMULE_HAVE_BITTORRENT
            if (m_torrentPanel && requireBitTorrent()) {
                switchToTab(TabTorrents);
                m_torrentPanel->promptAddTorrentData(name, bytes);
            }
#endif
            return;
        default:
            return;
        }
    });
    addPage(m_ircPanel);

    // Tab 7: Statistics
    m_statsPanel = new StatisticsPanel(this);
    connect(m_statsPanel, &StatisticsPanel::graphOptionsRequested, this,
            [this] { showOptionsDialog(OptionsDialog::PageStatistics); });
    addPage(m_statsPanel);

    // Tab 8: Usenet
    m_usenetPanel = new UsenetPanel(this);
    addPage(m_usenetPanel);

    // Reached from the Tools menu as well as the panel's own context menu, so
    // show the queue the URL is being added to. Connected here rather than in
    // buildToolsMenu(), which reruns on every aboutToShow and would stack one
    // connection per opening of the menu.
    connect(m_usenetPanel->addNzbUrlAction(), &QAction::triggered, this,
            [this] { switchToTab(TabUsenet); });

#ifdef EMULE_HAVE_BITTORRENT
    // Tab 9: Torrents. Last page, so leaving it out renumbers nothing.
    m_torrentPanel = new TorrentPanel(this);
    addPage(m_torrentPanel);
    connect(m_torrentPanel, &TorrentPanel::optionsRequested, this,
            [this] { showOptionsDialog(OptionsDialog::PageBitTorrent); });
    // Same reasoning as the Usenet URL action above
    connect(m_torrentPanel->addMagnetAction(), &QAction::triggered, this,
            [this] { switchToTab(TabTorrents); });
#endif

#ifdef EMULE_HAVE_HOSTER_JD
#ifndef EMULE_HAVE_BITTORRENT
    // keeps TabHoster at its index without the Torrents tab
    addPage(new QWidget(this));
#endif
    // Tab 10: Hoster downloads (hoster.md)
    m_hosterPanel = new HosterPanel(this);
    addPage(m_hosterPanel);
    connect(m_hosterPanel->addLinksAction(), &QAction::triggered, this,
            [this] { switchToTab(TabHoster); });
    // Click'n'Load: pages post links to this machine; the core may run on another one
    m_clickNLoad = new ClickNLoadServer(
        [panel = QPointer<HosterPanel>(m_hosterPanel)](const ClickNLoadServer::Post& post,
                                                       const ClickNLoadServer::Done& done) {
            if (!panel) {
                done(false, {});
                return;
            }
            panel->addClickNLoad(post, done);
        },
        this);
    connect(m_hosterPanel, &HosterPanel::hostersEnabledChanged, this, &MainWindow::updateClickNLoad);
    // switched on (or at start): what the clipboard holds now is old, only new copies count
    m_hosterClipboardPoll = new QTimer(this);
    m_hosterClipboardPoll->setInterval(1000);
    connect(m_hosterClipboardPoll, &QTimer::timeout, this, [this] {
        // a huge copy (a whole document) is no link list: the core takes 1 MiB at most
        if (const QString text = QApplication::clipboard()->text(); text.size() <= 1024 * 1024)
            checkHosterClipboard(text.trimmed());
    });
    connect(m_hosterPanel, &HosterPanel::clipboardWatchChanged, this, [this](bool on) {
        if (on) {
            m_lastHosterClipboard = QApplication::clipboard()->text().trimmed();
            m_hosterClipboardPoll->start();
        } else {
            m_hosterClipboardPoll->stop();
        }
    });
    connect(m_hosterPanel, &HosterPanel::clickNLoadArrived, this, [this] {
        restoreWindow();
        switchToTab(TabHoster);
    });
#endif
}


// ---------------------------------------------------------------------------
// ConnectionStatusWidget — world icon with eD2K/Kad connection arrows
// ---------------------------------------------------------------------------

ConnectionStatusWidget::ConnectionStatusWidget(QWidget* parent)
    : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setFixedSize(36, 18);
}

void ConnectionStatusWidget::setEd2kState(State s)
{
    if (m_ed2kState != s) {
        m_ed2kState = s;
        update();
    }
}

void ConnectionStatusWidget::setKadState(State s)
{
    if (m_kadState != s) {
        m_kadState = s;
        update();
    }
}

QColor ConnectionStatusWidget::colorForState(State s)
{
    switch (s) {
    case Connected:    return QColor(0x00, 0xAA, 0x00); // green
    case Firewalled:   return QColor(0xDD, 0xAA, 0x00); // yellow/amber
    case NoBuddy:      return QColor(0x1E, 0x6F, 0xFF); // blue
    case Disconnected: return QColor(0xCC, 0x22, 0x22); // red
    }
    return QColor(0xCC, 0x22, 0x22);
}

void ConnectionStatusWidget::paintEvent(QPaintEvent* /*event*/)
{
    // When using original icons, draw one of the 9 ConnectedXY.ico icons, or for Kad
    // without a buddy one of our 3 (scripts/generate_nobuddy_icons.py)
    if (thePrefs.useOriginalIcons()) {
        auto stateTag = [](State s) -> QLatin1String {
            switch (s) {
            case Connected:    return QLatin1String("High");
            case Firewalled:   return QLatin1String("Low");
            case NoBuddy:      return QLatin1String("NoBuddy");
            case Disconnected: return QLatin1String("Not");
            }
            return QLatin1String("Not");
        };
        const QString iconName = QStringLiteral(":/icons/Connected%1%2.ico")
            .arg(stateTag(m_ed2kState)).arg(stateTag(m_kadState));
        const QPixmap px = skinIcon(iconName).pixmap(size());
        QPainter p(this);
        p.drawPixmap(rect(), px);
        return;
    }

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);

    const int w = width();
    const int h = height();
    const int cx = w / 2;
    const int cy = h / 2;
    const int r = qMin(w, h) / 2 - 3;  // leave room for indicator dots

    // Draw world globe (simple circle with grid lines)
    p.setPen(QPen(QColor(0x55, 0x77, 0xBB), 1.0));
    p.setBrush(QColor(0xCC, 0xDD, 0xEE));
    p.drawEllipse(QPoint(cx, cy), r, r);

    // Horizontal and vertical grid lines
    p.setPen(QPen(QColor(0x88, 0xAA, 0xCC), 0.5));
    p.drawLine(cx - r, cy, cx + r, cy);
    p.drawLine(cx, cy - r, cx, cy + r);

    // Draw ellipse arcs for the globe effect
    p.drawEllipse(QRectF(cx - r * 0.4, cy - r, r * 0.8, r * 2.0));

    // Colored indicator dots: bottom-left = eD2K, bottom-right = Kad
    const int dotR = 2;
    p.setPen(Qt::NoPen);

    p.setBrush(colorForState(m_ed2kState));
    p.drawEllipse(QPoint(1 + dotR, h - 1 - dotR), dotR, dotR);

    p.setBrush(colorForState(m_kadState));
    p.drawEllipse(QPoint(w - 1 - dotR, h - 1 - dotR), dotR, dotR);
}

void ConnectionStatusWidget::mouseDoubleClickEvent(QMouseEvent* /*event*/)
{
    emit doubleClicked();
}

// ---------------------------------------------------------------------------
// Ed3kStatusIcon — ed3k globe/donkey with one state arrow
// ---------------------------------------------------------------------------

Ed3kStatusIcon::Ed3kStatusIcon(QWidget* parent)
    : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setFixedSize(16, 16);
}

void Ed3kStatusIcon::setState(ConnectionStatusWidget::State s)
{
    if (m_state != s) {
        m_state = s;
        update();
    }
}

void Ed3kStatusIcon::paintEvent(QPaintEvent* /*event*/)
{
    const qreal dpr = devicePixelRatioF();
    if (m_base.isNull() || !qFuzzyCompare(m_base.devicePixelRatio(), dpr))
        m_base = skinIcon(QStringLiteral(":/icons/Ed3k.ico")).pixmap(size(), dpr);

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.drawPixmap(rect(), m_base);

    // up arrow bottom-left, where ConnectedXY.ico puts the eD2K one; donkey stays visible
    const QPolygonF arrow{{3.5, 6.0}, {7.5, 10.5}, {5.25, 10.5}, {5.25, 15.0},
                          {1.75, 15.0}, {1.75, 10.5}, {-0.5, 10.5}};
    p.setPen(QPen(QColor(0xF4, 0xF4, 0xF4), 1.0));   // light rim: reads on the red globe
    p.setBrush(ConnectionStatusWidget::colorForState(m_state));
    p.drawPolygon(arrow.translated(0.5, 0.0));
}

void Ed3kStatusIcon::mouseDoubleClickEvent(QMouseEvent* /*event*/)
{
    emit doubleClicked();
}

QString MainWindow::skinsDir() const
{
    const QString dir = thePrefs.configDir() + QStringLiteral("/skins");
    return QDir(dir).exists() ? dir : QString{};
}

void MainWindow::applySkinProfile(const QString& path, bool userChoice)
{
    theUiState.setSkinProfilePath(path);

    const ThemeChoice previousTheme = m_skinEngine.theme();
    if (path.isEmpty()) {
        m_skinEngine.clear();
    } else {
        m_skinEngine.loadProfile(path);
    }
    // a re-applied update only moves the theme when its Theme= changed
    if (userChoice || m_skinEngine.theme() != previousTheme)
        adoptSkinTheme(previousTheme, m_skinEngine.theme(), path.isEmpty());

    SkinColors::instance().setColors(m_skinEngine.colors(), m_skinEngine.listImages());
    if (SkinIcons::instance().setFiles(m_skinEngine.iconFiles()))
        refreshSkinIcons();
    rebuildToolbar();
}

void MainWindow::openSkinBrowser()
{
    if (!m_skinBrowser) {
        m_skinBrowser = new SkinBrowserDialog(m_versionChecker, m_skinInstaller, this);
        m_skinBrowser->setAttribute(Qt::WA_DeleteOnClose);
        connect(m_skinBrowser, &SkinBrowserDialog::applySkin, this, &MainWindow::applyInstalledSkin);
        connect(m_skinBrowser, &SkinBrowserDialog::restoreDefaultSkin, this, &MainWindow::restoreDefaultSkin);
    }
    // from Options (Display page): hosted on it, else the modal blocks it
    ModalHost::show(m_skinBrowser, this);
}

void MainWindow::adoptSkinTheme(ThemeChoice previous, ThemeChoice next, bool isDefault)
{
    // Default skin = system theme; a Theme=system profile only undoes a theme the
    // previous profile forced, a hand-picked one stays
    const int current = theUiState.colorScheme();
    int target = current;
    if (next != ThemeChoice::System)
        target = static_cast<int>(next);
    else if (isDefault || (previous != ThemeChoice::System && current == static_cast<int>(previous)))
        target = static_cast<int>(ThemeChoice::System);
    if (target == current)
        return;

    theUiState.setColorScheme(target);
    if (applyColorScheme(target, false))
        refreshThemedWidgets();
    else
        logInfo(QStringLiteral("Skin theme takes effect after a restart"));
    // Options behind the skin browser: its OK must not undo this
    if (auto* options = findChild<OptionsDialog*>(Qt::FindDirectChildrenOnly))
        options->syncColorScheme();
}

void MainWindow::applyInstalledSkin(const QString& id)
{
    loadInstalledSkin(id, true);
}

void MainWindow::loadInstalledSkin(const QString& id, bool userChoice)
{
    const QString profile = SkinInstaller::profilePath(id);
    if (profile.isEmpty())
        return;
    // the bundle's strip, else drop one left by another bundle; a hand-picked strip stays
    const QString strip = SkinInstaller::toolbarStripPath(SkinInstaller::skinDir(id));
    if (!strip.isEmpty()) {
        theUiState.setToolbarSkinPath(strip);
        clearToolbarSkin();
    } else if (!SkinInstaller::bundleIdOf(theUiState.toolbarSkinPath()).isEmpty()) {
        theUiState.setToolbarSkinPath(QString{});
        clearToolbarSkin();
    }
    applySkinProfile(profile, userChoice);   // rebuilds the toolbar
    logInfo(QStringLiteral("Skin %1 applied").arg(id));
}

void MainWindow::restoreDefaultSkin()
{
    theUiState.setToolbarSkinPath(QString{});
    clearToolbarSkin();
    applySkinProfile(QString{});
}

void MainWindow::onSkinInstalled(const QString& id, bool ok)
{
    // bundleIdOf needs the installed copy, so compare the folder instead
    const QString dir = QDir::cleanPath(SkinInstaller::skinDir(id)) + QLatin1Char('/');
    const QString active = QDir::cleanPath(theUiState.skinProfilePath());
    if (ok && active.startsWith(dir))
        loadInstalledSkin(id, false);
    if (m_skinBrowser)
        m_skinBrowser->refreshStates();
}

// ---------------------------------------------------------------------------
// Toolbar speed graph — replayed from the daemon
// ---------------------------------------------------------------------------

void MainWindow::pollSpeedHistory()
{
    if (!m_ipc || !m_ipc->isConnected() || !m_speedGraph)
        return;

    Ipc::IpcMessage req(Ipc::IpcMsgType::GetSpeedHistory);
    req.append(static_cast<qint64>(m_speedSeq));
    m_ipc->sendPoll(this, std::move(req), [this](const Ipc::IpcMessage& resp) {
        if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0) || !m_speedGraph)
            return;
        applySpeedHistory(resp.fieldMap(1));
    });
}

void MainWindow::applySpeedHistory(const QCborMap& snapshot)
{
    const auto epoch = static_cast<quint32>(
        snapshot.value(QStringLiteral("epoch")).toInteger());
    const auto oldestSeq = static_cast<quint32>(
        snapshot.value(QStringLiteral("oldestSeq")).toInteger());

    // What we hold is only usable if it is still a prefix of the daemon's history:
    // a different epoch means the daemon restarted or statistics were reset, and an
    // oldestSeq past our own means samples aged out while we were away.
    if (epoch != m_speedEpoch || oldestSeq > m_speedSeq + 1) {
        m_speedGraph->clear();
        m_speedSeq = 0;
        m_speedEpoch = epoch;
    }

    const QCborArray samples = snapshot.value(QStringLiteral("samples")).toArray();
    for (const auto& v : samples) {
        const QCborArray s = v.toArray();
        if (s.size() < 3)
            continue;
        m_speedSeq = static_cast<quint32>(s.at(0).toInteger());
        m_speedGraph->appendSample(s.at(1).toDouble(), s.at(2).toDouble());
    }
}

void MainWindow::cycleTab(int direction)
{
    // Toolbar order, which the user can rearrange; a hidden button is skipped.
    QList<QAction*> tabs = m_tabGroup ? m_tabGroup->actions() : QList<QAction*>{};
    tabs.removeIf([](const QAction* a) { return isTabHidden(a->data().toInt()); });
    if (tabs.isEmpty())
        return;
    const auto count = static_cast<int>(tabs.size());
    int pos = 0;
    for (int i = 0; i < count; ++i) {
        if (tabs[i]->data().toInt() == m_pages->currentIndex()) {
            pos = i;
            break;
        }
    }
    pos = (pos + direction + count) % count;
    switchToTab(static_cast<Tab>(tabs[pos]->data().toInt()));
}

void MainWindow::onClientSharedFilesReceived(const Ipc::IpcMessage& msg)
{
    // [clientHash, userName, searchID, first]
    const auto searchID = static_cast<uint32_t>(msg.fieldInt(2));
    if (searchID == 0 || !m_searchPanel)
        return;
    // One push per directory: only the first may take the user to the list (#328)
    const bool first = msg.fieldBool(3);
    m_searchPanel->showClientSharedFiles(searchID, msg.fieldString(1), first);
    if (first)
        switchToTab(TabSearch);
}

void MainWindow::handleOtherEd2kLinks(const Ed2kLinkImporter::OtherLinks& links, QWidget* parent)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // server.met URLs: merged without asking, as MFC
    for (const QString& url : links.serverLists) {
        if (m_serverPanel)
            m_serverPanel->updateServerMetFromUrl(url);
    }

    if (!links.servers.isEmpty() && m_serverPanel) {
        m_serverPanel->addServerLinks({links.servers.cbegin(), links.servers.cend()});
    }

    // nodes.dat: MFC asks, "to avoid accidental / malicious updating"
    for (const QString& url : links.nodesLists) {
        if (QMessageBox::question(
                parent ? parent : this, tr("eD2K Link"),
                tr("Do you want to download and use the Kad nodes file from\n%1 ?").arg(url),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            continue;
        Ipc::IpcMessage msg(Ipc::IpcMsgType::ImportKadNodes);
        msg.append(url);
        m_ipc->sendRequest(std::move(msg), [self = QPointer<MainWindow>(this)](const Ipc::IpcMessage& resp) {
            if (self)
                IpcFeedback::checkOrWarn(resp, self, tr("Kademlia"));
        });
    }

    // A search starts only while a network is up (MFC ProcessEd2kSearchLinkRequest)
    if (!links.searches.isEmpty() && m_searchPanel) {
        switchToTab(TabSearch);
        if (m_ed2kConnected || m_kadConnected) {
            for (const QString& term : links.searches)
                m_searchPanel->startSearchFromExternal(term);
        }
    }
}

void MainWindow::onCoreLinkChanged()
{
    if (!m_ipc)
        return;

    using Link = IpcClient::CoreLink;
    const Link link = m_ipc->coreLink();
    const int attempts = m_ipc->connectAttempts();

    QString text;
    switch (link) {
    case Link::Offline:
        text = tr("Not connected to the core");
        break;
    case Link::Starting:
        text = tr("Starting the core…");
        break;
    case Link::Connecting:
        // The first tries pass in a blink; a count only once it drags on
        text = attempts > 3 ? tr("Connecting to the core… (attempt %1)").arg(attempts)
                            : tr("Connecting to the core…");
        break;
    case Link::Handshaking:
        text = tr("Waiting for the core to answer…");
        break;
    case Link::Loading:
        text = coreLoadingText();
        break;
    case Link::Ready:
        text = tr("Connected to the core");
        break;
    case Link::NotResponding:
        text = tr("The core is not responding — retrying (attempt %1)").arg(attempts);
        break;
    case Link::Refused:
        text = tr("The core refused the connection: %1").arg(m_ipc->refusalText());
        break;
    }
    statusBar()->clearMessage();
    setStatusMessage(text);

    // The first dial of a start or reconnect passes in a blink: no icon for it
    if (m_statusReconnect) {
        const bool down = link == Link::Offline || link == Link::NotResponding || link == Link::Refused
                          || (link == Link::Connecting && attempts > 1);
        m_statusReconnect->setVisible(down);
    }

    // The lists the core holds back until its files are read would otherwise sit
    // empty without a word. The server and Kad lists are answered meanwhile.
    const QString notice = link == Link::Loading
        ? tr("The core is still loading its files…") : QString();
    for (QWidget* panel : {static_cast<QWidget*>(m_transferPanel),
                           static_cast<QWidget*>(m_sharedFilesPanel)}) {
        if (!panel)
            continue;
        for (QTreeView* view : panel->findChildren<QTreeView*>()) {
            if (view->property("emptyNotice").toString() == notice)
                continue;
            view->setProperty("emptyNotice", notice);
            view->viewport()->update();
        }
    }
}

void MainWindow::raiseBlockingDialog()
{
    // A reply handler sits in a dialog's event loop and no further reply is
    // handled until it returns. Behind another window, or with this one in the
    // tray, that dialog is invisible and the GUI looks dead: bring it forward.
    QWidget* modal = QApplication::activeModalWidget();
    logWarning(QStringLiteral("IPC replies are waiting for an open dialog%1")
                   .arg(modal ? QStringLiteral(": ") + modal->windowTitle() : QString()));
    if (!modal)
        return;
    modal->show();
    modal->raise();
    modal->activateWindow();
}

QString MainWindow::coreLoadingText() const
{
    const QString stage = m_ipc ? m_ipc->loadStage() : QString();
    if (stage == QLatin1String("credits"))
        return tr("The core is loading: client credits…");
    if (stage == QLatin1String("known-files"))
        return tr("The core is loading: known files…");
    if (stage == QLatin1String("shared-files"))
        return tr("The core is loading: shared files…");
    if (stage == QLatin1String("part-files"))
        return tr("The core is loading: downloads…");
    if (stage == QLatin1String("network"))
        return tr("The core is starting its networks…");
    return tr("The core is loading its files…");
}

AddEd3kFolderDialog::Context MainWindow::ed3kFolderContext()
{
    AddEd3kFolderDialog::Context ctx;
    ctx.parent = this;
    ctx.ipc = m_ipc;
    ctx.categories = m_transferPanel ? m_transferPanel->categoryNames() : QStringList();
    ctx.newCategory = m_transferPanel ? m_transferPanel->newCategoryFn() : nullptr;
    ctx.category = m_searchPanel ? m_searchPanel->downloadCategory() : 0;
    ctx.taken = [self = QPointer(this)] {
        if (self)
            self->switchToTab(TabTransfers);
    };
    return ctx;
}

void MainWindow::addPage(QWidget* page)
{
    // Resizes the page with the window down to its minimum size hint, scrolls below
    // it: squeezed past that, Qt's layouts draw controls over each other
    auto* scroll = new QScrollArea(m_pages);
    scroll->setWidget(page);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->viewport()->setAutoFillBackground(false);
    m_pages->addWidget(scroll);
}

void MainWindow::setStatusRole(QLabel* label, int role)
{
    label->setProperty("textRole", role);
    label->setStyleSheet(role < 0
        ? QString{}
        : QStringLiteral("color: %1;").arg(roleColorName(static_cast<TextRole>(role))));
}

QStringList MainWindow::droppedLinks(const QMimeData* mime)
{
    QStringList links = gui::linkDropLinks(mime);
    if (!thePrefs.ed3kEnabled())
        links.removeIf([](const QString& link) { return link.startsWith(QStringLiteral("ed3k:"), Qt::CaseInsensitive); });
    return links;
}

bool MainWindow::isOurDrop(const QMimeData* mime)
{
    if (!gui::collectionDropFiles(mime).isEmpty() || !droppedLinks(mime).isEmpty())
        return true;
    if (!gui::nzbDropCandidates(mime).isEmpty())
        return true;
    if (thePrefs.ed3kEnabled() && !gui::ed3kFolderDropFiles(mime).isEmpty())
        return true;
#ifdef EMULE_HAVE_HOSTER_JD
    if (!gui::containerDropFiles(mime).isEmpty())
        return true;
#endif
#ifdef EMULE_HAVE_BITTORRENT
    return !gui::torrentDropFiles(mime).isEmpty();
#else
    return false;
#endif
}

void MainWindow::updateTransferStateIcon(bool uploading, bool downloading)
{
    // MFC ShowTransferStateIcon: bit 0 = down, bit 1 = up
    static constexpr const char* kIcons[] = {
        ":/icons/Up0down0.ico", ":/icons/Up0down1.ico",
        ":/icons/Up1down0.ico", ":/icons/Up1down1.ico",
    };
    const int idx = (downloading ? 1 : 0) | (uploading ? 2 : 0);
    if (!m_statusUpDownIcon || idx == m_transferStateIcon)
        return;
    m_transferStateIcon = idx;
    m_statusUpDownIcon->setPixmap(
        skinIcon(QString::fromLatin1(kIcons[idx])).pixmap(16, 16));
}

bool MainWindow::lowIdHintDue() const
{
    if (!m_firstStartWizardAllowed || m_lowIdHintShown || theUiState.lowIdHintDisabled()
        || theUiState.startCount() < 3)
        return false;
    if (m_ed3kClosedPort != 0 && theUiState.portsNeedOpening(UiState::PortNetwork::Ed3k))
        return true;
    // Kad found us open: an eD2K Low ID is the server's callback failing, not our ports
    if (m_kadConnected && !m_kadFirewalled)
        return false;
    // eD2K with a High ID disagrees
    if (m_ed2kConnected && !m_ed2kLowID)
        return false;
    // eD2K Low ID is enough while Kad is off, connecting or still checking
    return (m_ed2kConnected && m_ed2kLowID) || kadFirewalledVerified();
}

bool MainWindow::kadFirewalledVerified() const
{
    // only a finished check: its startup default and one awaiting TCP acks read firewalled
    return m_kadConnected && m_kadFirewalled && m_kadFirewalledVerified;
}

void MainWindow::notePorts(UiState::PortNetwork network, int tcp, int udp, bool open)
{
    const QString core = m_ipc && !m_ipc->isLocalConnection() ? m_ipc->daemonHost() : QString();
    if (!theUiState.notePorts(network, core, tcp, udp, open))
        return;
    logInfo(QStringLiteral("%1 ports changed from open ones: the Low ID hint may show again")
                .arg(network == UiState::PortNetwork::Ed3k ? QStringLiteral("ed3k") : QStringLiteral("eD2K")));
    m_lowIdHintShown = false;
    scheduleLowIdHint();
}

void MainWindow::watchEd3kPort(const QCborMap& status)
{
    const auto num = [&](QLatin1StringView key) { return status.value(key).toInteger(); };
    const int port = status.value(QStringLiteral("running")).toBool() ? int(num(QLatin1StringView("udpPort"))) : 0;
    const bool open = num(QLatin1StringView("class4")) == 1 || num(QLatin1StringView("class6")) == 1
                      || status.value(QStringLiteral("router")).toBool();
    // a probe failed; "no node could test it yet" is no verdict
    const bool closed = status.value(QStringLiteral("kadConnected")).toBool()
                        && NetworkInfoDialog::ed3kFirewalled(status) && num(QLatin1StringView("natUntested")) == 0;
    m_ed3kClosedPort = closed ? port : 0;
    if (port != 0)
        notePorts(UiState::PortNetwork::Ed3k, 0, port, open);
    scheduleLowIdHint();
}

void MainWindow::scheduleLowIdHint()
{
    if (!lowIdHintDue()) {
        if (m_lowIdHintTimer)
            m_lowIdHintTimer->stop();
        return;
    }
    if (!m_lowIdHintTimer) {
        m_lowIdHintTimer = new QTimer(this);
        m_lowIdHintTimer->setSingleShot(true);
        // Firewall checks and reconnects settle within this; a short Low ID is no news
        m_lowIdHintTimer->setInterval(2 * 60 * 1000);
        connect(m_lowIdHintTimer, &QTimer::timeout, this, [this] {
            if (lowIdHintDue())
                showLowIdHint();
        });
    }
    if (!m_lowIdHintTimer->isActive())
        m_lowIdHintTimer->start();
}

void MainWindow::showLowIdHint()
{
    m_lowIdHintShown = true;
    const bool ed2kLow = m_ed2kConnected && m_ed2kLowID;
    const bool kadLow = kadFirewalledVerified();
    const bool ed2kOpen = (m_ed2kConnected && !m_ed2kLowID) || (m_kadConnected && !m_kadFirewalled);
    const bool ed3kOnly = m_ed3kClosedPort != 0 && (ed2kOpen || (!ed2kLow && !kadLow));
    logInfo(QStringLiteral("Low ID hint shown (eD2K Low ID: %1, Kad firewalled: %2, closed ed3k port: %3)")
                .arg(ed2kLow ? QStringLiteral("yes") : QStringLiteral("no"),
                     kadLow ? QStringLiteral("yes") : QStringLiteral("no"))
                .arg(m_ed3kClosedPort));
    const QString cause = ed3kOnly
        ? tr("Other ed3k nodes cannot connect to you: your new ed3k UDP port %1 is not open.")
              .arg(m_ed3kClosedPort)
        : ed2kLow && kadLow
        ? tr("Other clients cannot connect to you: eD2K gives you a Low ID and Kad "
             "reports you as firewalled.")
        : ed2kLow
        ? tr("Other clients cannot connect to you: eD2K gives you a Low ID.")
        : tr("Other clients cannot connect to you: Kad's firewall check reports you "
             "as firewalled.");
    QMessageBox box(QMessageBox::Information, tr("Low ID"),
                    cause + QStringLiteral("\n\n")
                        + tr("You get fewer sources and slower downloads, and two Low ID "
                             "clients can rarely exchange data. Usually your router or "
                             "firewall does not forward your ports. UPnP or a port "
                             "forwarding rule in your router fixes it in most cases."),
                    QMessageBox::Close, this);
    // native macOS alert closes on every button: keep the Qt box so More Info stays open
    box.setOption(QMessageBox::Option::DontUseNativeDialog);
    VpnPromo::addTo(box, VpnPromo::Pitch::HighId);
    auto* settingsBtn = box.addButton(tr("Open Connection Settings"), QMessageBox::AcceptRole);
    auto* infoBtn = box.addButton(tr("More Info"), QMessageBox::HelpRole);
    // website button keeps the box open: drop the button box's close hook
    QObject::disconnect(infoBtn, &QAbstractButton::clicked, nullptr, nullptr);
    connect(infoBtn, &QAbstractButton::clicked, &box, [] {
        QDesktopServices::openUrl(QUrl(QString(kWebsiteUrl) + QStringLiteral("/help/low-id/")));
    });
    box.setDefaultButton(settingsBtn);
    auto* dontShow = new QCheckBox(tr("Don't show this again"), &box);
    box.setCheckBox(dontShow);
    box.exec();

    if (dontShow->isChecked())
        theUiState.setLowIdHintDisabled(true);
    if (box.clickedButton() == settingsBtn)
        showOptionsDialog(ed3kOnly ? OptionsDialog::PageEd3kConnection : OptionsDialog::PageConnection);
}

bool MainWindow::requireBitTorrent()
{
    return requireFeature(thePrefs.btEnabled(), tr("BitTorrent Disabled"),
                          tr("BitTorrent is turned off, so torrents and magnet links cannot be added.\n\n"
                             "Turn it on under Options → BitTorrent, then try again."),
                          OptionsDialog::PageBitTorrent);
}

bool MainWindow::requireUsenet()
{
    return requireFeature(thePrefs.usenetEnabled(), tr("Usenet Disabled"),
                          tr("Usenet is turned off, so NZB files and links cannot be added.\n\n"
                             "Turn it on under Options → Usenet, then try again."),
                          OptionsDialog::PageUsenet);
}

bool MainWindow::requireHoster()
{
    return requireFeature(thePrefs.hosterDownloadsOn(), tr("Hoster Downloads Disabled"),
                          tr("Hoster downloads are turned off, so link containers cannot be opened.\n\n"
                             "Turn them on under Options → ed3k → Hoster, then try again."),
                          OptionsDialog::PageEd3kHoster);
}

bool MainWindow::isTabHidden(int tab)
{
    if (singleTransferHides(tab))
        return true;
    if (tab == TabUsenet)
        return !thePrefs.usenetEnabled();
    if (tab == TabTorrents)
        return !thePrefs.btEnabled();
    // hoster downloads run on the ed3k node: shown while both are on
    if (tab == TabHoster) {
#ifdef EMULE_HAVE_ED3K
        return !thePrefs.hosterDownloadsOn();
#else
        return true;
#endif
    }
    return false;
}

void MainWindow::showNetworkDetails(const QString& network, const QString& id)
{
    if (network == QLatin1String("torrent") && m_torrentPanel) {
        m_torrentPanel->showDetails(id);
    } else if (network == QLatin1String("usenet") && m_usenetPanel) {
        m_usenetPanel->showDetails(id);
    } else if (network == QLatin1String("hoster") && m_hosterPanel) {
        // no dialog of its own: its row there ("h<id>")
        switchToTab(TabHoster);
        m_hosterPanel->showItem(id.mid(1).toLongLong());
    }
}

void MainWindow::previewNetworkJob(const QString& network, const QString& id)
{
    if (network == QLatin1String("torrent") && m_torrentPanel)
        m_torrentPanel->previewTorrent(id);
    else if (network == QLatin1String("usenet") && m_usenetPanel)
        m_usenetPanel->previewRelease(id);
    else if (network == QLatin1String("hoster") && m_hosterPanel)
        m_hosterPanel->previewItem(id.mid(1).toLongLong());
}

bool MainWindow::singleTransferHides(int tab)
{
#ifdef EMULE_HAVE_ED3K
    switch (tab) {
    case TabTorrents: return thePrefs.btSingleTransferOn();
    case TabUsenet:   return thePrefs.usenetSingleTransferOn();
    case TabHoster:   return thePrefs.hosterSingleTransferOn();
    default:          return false;
    }
#else
    Q_UNUSED(tab)
    return false;
#endif
}

bool MainWindow::restoreToolbarButton(ToolbarButtonId id)
{
    if (!findButtonDef(id))
        return false;   // not in this build
    QList<int> order = theUiState.toolbarButtonOrder();
    if (order.isEmpty() || order.contains(int(id)))
        return false;   // default order or already there
    // after its feature neighbours (Usenet, Torrents), else before Statistics, else at the end
    qsizetype pos = -1;
    for (const auto anchor : {ToolbarButtonId::Usenet, ToolbarButtonId::Torrents}) {
        if (anchor == id)
            break;
        if (const qsizetype i = order.indexOf(int(anchor)); i >= 0)
            pos = i + 1;
    }
    if (pos < 0)
        pos = order.indexOf(int(ToolbarButtonId::Statistics));
    if (pos < 0)
        pos = order.size();
    order.insert(pos, int(id));
    theUiState.setToolbarButtonOrder(order);
    return true;
}

void MainWindow::updateAttachIndicator()
{
    if (!m_statusAttach)
        return;
    const auto& attach = CoreAttachment::instance();
    m_statusAttach->setPixmap(attach.icon(palette().color(QPalette::WindowText)).pixmap(16, 16));
    m_statusAttach->setToolTip(attach.toolTip());
}

void MainWindow::refreshSkinIcons()
{
    // MFC ApplySkin → OnSysColorChange: every window reloads its icons. Ours resolve
    // the skin when painted; only copies taken as pixmaps need setting again.
    updateTrayIcon(true);
    if (const int shown = std::exchange(m_transferStateIcon, -1); shown >= 0)
        updateTransferStateIcon(shown & 2, shown & 1);
    showChatState(m_statusChatState);
    if (m_statusEd3kIcon)
        m_statusEd3kIcon->refreshSkin();
    for (QWidget* widget : QApplication::allWidgets())
        widget->update();
}

void MainWindow::showSpeedPopup()
{
    if (!m_speedPopup) {
        m_speedPopup = new SpeedLimitPopup(this);
        m_speedPopup->setIpcClient(m_ipc);
        connect(m_speedPopup, &SpeedLimitPopup::optionsRequested, this,
                [this] { showOptionsFromOutside(OptionsDialog::PageConnection); });
        connect(m_speedPopup->speedWidget(), &SpeedLimitWidget::limitsChanged,
                this, &MainWindow::updateSpeedLimitTip);
    }
    m_speedPopup->showAbove(m_statusSpeed);
}

void MainWindow::showChatState(int state)
{
    m_statusChatState = state;
    m_statusChat->setPixmap(
        state == 0 ? QPixmap()
                   : skinIcon(state == 1 ? QStringLiteral(":/icons/Message.ico")
                                         : QStringLiteral(":/icons/MessagePending.ico"))
                         .pixmap(16, 16));
    m_statusChat->setToolTip(state == 0 ? QString() : tr("New message — double-click to read"));
}

void MainWindow::setChatUnread(Tab tab, bool unread)
{
    if (unread == m_unreadTabs.contains(tab))
        return;
    if (unread)
        m_unreadTabs.insert(tab);
    else
        m_unreadTabs.remove(tab);
    applyToolbarBadges();
}

void MainWindow::applyToolbarBadges()
{
    const bool on = thePrefs.chatUnreadBadge();
    for (QAction* action : std::as_const(m_toolbarActions)) {
        const QVariant tab = action->data();
        const QIcon base = action->property("baseIcon").value<QIcon>();
        if (!tab.isValid() || base.isNull())
            continue;
        const bool badge = on && m_unreadTabs.contains(tab.toInt());
        if (action->property("badged").toBool() == badge)
            continue;
        action->setProperty("badged", badge);
        action->setIcon(badge ? BadgeIcons::withAlertBadge(base) : base);
    }
    // the status bar icon (MFC SBarChatMsg) under the same option; none yet while the
    // constructor builds the toolbar before setupStatusBar (crash: null m_chatBlink)
    if (!m_chatBlink)
        return;
    if (!on || m_unreadTabs.isEmpty()) {
        m_chatBlink->stop();
        m_chatBlinkOn = true;   // the next one starts on the Message phase
        showChatState(0);
    } else if (!m_chatBlink->isActive()) {
        m_chatBlink->start();
        showChatState(1);
    }
}

void MainWindow::chatAttention(bool mention, bool soundDone)
{
    const int alert = thePrefs.chatAlert();
    if (!isActiveWindow()
        && (alert == Preferences::ChatAlertAll || (alert == Preferences::ChatAlertMention && mention)))
        QApplication::alert(this);
    if (!thePrefs.chatSound() || soundDone)
        return;
    if (m_chatSoundClock.isValid() && m_chatSoundClock.elapsed() < 2000)
        return;   // a busy channel: one sound per 2 s
    m_chatSoundClock.start();
    const QString file = thePrefs.notifySoundFile();
    if (thePrefs.notifySoundType() == 1 && !file.isEmpty() && QFile::exists(file)) {
        if (!m_notifySound)
            m_notifySound = new QSoundEffect(this);
        m_notifySound->setSource(QUrl::fromLocalFile(file));
        m_notifySound->play();
    } else {
        QApplication::beep();
    }
}

QWidget* MainWindow::addStatusPane(const QString& icon, QLabel*& label)
{
    auto* pane = new QWidget(this);
    auto* layout = new QHBoxLayout(pane);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);
    auto* iconLabel = new QLabel(pane);
    iconLabel->setFixedSize(16, 16);
    iconLabel->setScaledContents(true);
    setSkinPixmap(iconLabel, icon);
    layout->addWidget(iconLabel);
    label = new QLabel(pane);
    shrinkableStatusLabel(label);
    layout->addWidget(label);
    statusBar()->addPermanentWidget(pane);
    return pane;
}

void MainWindow::shrinkableStatusLabel(QLabel* label)
{
    // A narrow window clips these info panes (as MFC's) instead of the message or network panes
    label->setMinimumWidth(label->fontMetrics().averageCharWidth() * 6);
}

void MainWindow::updateFreeSpaceLabel()
{
    if (!m_statusFreeSpace)
        return;
    QString key = QStringLiteral("incoming");
    switch (m_pages ? m_pages->currentIndex() : -1) {
    case TabTorrents: key = QStringLiteral("torrent"); break;
    case TabUsenet: key = QStringLiteral("usenet"); break;
    case TabHoster: key = QStringLiteral("hoster"); break;
    default: break;
    }
    // a network that is off has no row: its window is hidden anyway
    QCborMap folder = m_saveFolderSpace.value(key).toMap();
    if (folder.isEmpty())
        folder = m_saveFolderSpace.value(QStringLiteral("incoming")).toMap();
    if (!thePrefs.showStatusBarFreeSpace() || folder.isEmpty()) {
        m_statusFreeSpaceWidget->hide();
        return;
    }
    const QCborValue free = folder.value(QStringLiteral("free"));
    m_statusFreeSpace->setText(tr("Free space: %1")
                                   .arg(free.isInteger() ? formatByteSize(free.toInteger()) : tr("N/A")));
    m_statusFreeSpacePath = folder.value(QStringLiteral("path")).toString();
    m_statusFreeSpaceWidget->setToolTip(QDir::toNativeSeparators(m_statusFreeSpacePath));
    m_statusFreeSpaceWidget->show();
}

void MainWindow::openFreeSpaceDisk()
{
    // a remote core's path names a disk of another machine
    if (m_statusFreeSpacePath.isEmpty() || !m_ipc || !m_ipc->isLocalConnection())
        return;
    openLocal(this, m_statusFreeSpacePath);
}

void MainWindow::updateSessionTotalsLabel()
{
    if (!m_statusSessionTotals)
        return;
    if (!thePrefs.showStatusBarSessionTotals() || m_sessionTotals.isEmpty()) {
        m_statusSessionTotalsWidget->hide();
        return;
    }
    static constexpr std::pair<QLatin1StringView, const char*> kNetworks[] = {
        {QLatin1StringView("ed2k"), QT_TR_NOOP("eD2K")},
        {QLatin1StringView("ed3k"), QT_TR_NOOP("ed3k")},
        {QLatin1StringView("bt"), QT_TR_NOOP("BitTorrent")},
        {QLatin1StringView("usenet"), QT_TR_NOOP("Usenet")},
        {QLatin1StringView("hoster"), QT_TR_NOOP("Hoster")},
    };
    qint64 down = 0;
    qint64 up = 0;
    QStringList lines;
    for (const auto& [key, name] : kNetworks) {
        const QCborArray pair = m_sessionTotals.value(QString(key)).toArray();
        const qint64 d = pair.at(0).toInteger();
        const qint64 u = pair.at(1).toInteger();
        down += d;
        up += u;
        if (d > 0 || u > 0)   // a network that moved nothing would only be noise
            lines.append(tr("%1: Down %2 / Up %3").arg(tr(name), formatByteSize(d), formatByteSize(u)));
    }
    m_statusSessionTotals->setText(tr("Session: Down %1 / Up %2")
                                       .arg(formatByteSize(down), formatByteSize(up)));
    m_statusSessionTotalsWidget->setToolTip(lines.isEmpty() ? tr("Nothing transferred since the core started")
                                                      : lines.join(QLatin1Char('\n')));
    m_statusSessionTotalsWidget->show();
}

// MFC CemuleDlg::ShowUserCount: "Users:ed2k(kad)|Files:ed2k(kad)" when both are up
void MainWindow::updateNetworkStatsLabel()
{
    if (!m_statusUsersLabel)
        return;
    const auto n = [](quint32 v) { return formatShortNumber(v, 1); };
    QString users, files;
    if (m_ed2kConnected && m_kadConnected) {
        users = QStringLiteral("%1 (%2)").arg(n(m_ed2kUsers), n(m_kadUsers));
        files = QStringLiteral("%1 (%2)").arg(n(m_ed2kFiles), n(m_kadFiles));
    } else if (m_ed2kConnected) {
        users = n(m_ed2kUsers);
        files = n(m_ed2kFiles);
    } else if (m_kadConnected) {
        users = n(m_kadUsers);
        files = n(m_kadFiles);
    } else {
        users = files = QStringLiteral("0");
    }
    m_statusUsersLabel->setText(tr("Users: %1 | Files: %2").arg(users, files));
}

void MainWindow::onWaylandWindowStateChanged(Qt::WindowState state)
{
    // Qt sends xdg_toplevel.set_minimized and at once reports the window as not
    // minimized (the protocol has no such state), so changeEvent() never sees it.
    // This signal is the only trace. A compositor-side minimize (server-side title
    // bar on KDE/sway, GNOME's Super+H) leaves none: the window just goes down.
    // KWin's xdg "suspended" is no substitute: it also comes on a desktop switch.
    if (state != Qt::WindowMinimized || !trayInUse() || !thePrefs.minimizeToTray())
        return;
    // Widget state still holds maximized here; Qt's "not minimized" report comes later
    const Qt::WindowStates keep = windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen);
    // Deferred: the request comes from inside the decoration's mouse handler, and
    // hide() tears down the surface that decoration draws on
    QTimer::singleShot(0, this, [this, keep] {
        if (!isVisible() || !ensureTrayIconShown())
            return;
        m_trayHiddenState = keep;
        hide();
    });
}

bool MainWindow::ensureTrayIconShown()
{
    if (!trayInUse())
        return false;
#ifdef Q_OS_WIN
    // Not geometry(): invalid for an icon in the overflow area as well (Server 2019), and
    // hide() + show() on such a healthy icon lost it when the shell was busy
    if (trayIconRegistered()) {
        m_trayLostLogged = false;
        return true;
    }
    if (readdTrayIcon()) {
        m_trayLostLogged = false;
        logInfo(QStringLiteral("Tray icon was missing from the notification area, re-added"));
        return true;
    }
    if (!std::exchange(m_trayLostLogged, true))
        logWarning(QStringLiteral("Tray icon not in the notification area, retrying"));
    return false;
#else
    return true;
#endif
}

bool MainWindow::requireFeature(bool on, const QString& title, const QString& text, int page)
{
    if (on)
        return true;
    QMessageBox box(QMessageBox::Information, title, text, QMessageBox::Cancel, this);
    auto* openOptions = box.addButton(tr("Open Options"), QMessageBox::AcceptRole);
    box.setDefaultButton(openOptions);
    box.exec();
    if (box.clickedButton() == openOptions)
        showOptionsDialog(page);
    return false;
}

void MainWindow::liftAbovePinned(QWidget* w, bool on)
{
    // macOS: a dialog stays at normal level, below the pinned main window, even with
    // it as parent. Windows: an unowned one does. Menus and tooltips sit above anyway.
    if (!w->isWindow())
        return;
    const Qt::WindowType type = w->windowType();
    if (type != Qt::Window && type != Qt::Dialog && type != Qt::Sheet && type != Qt::Tool)
        return;
    static constexpr char kLifted[] = "emuleLiftedAbovePin";
    if (on == w->windowFlags().testFlag(Qt::WindowStaysOnTopHint))
        return;   // own pin (MiniMule) or already done
    if (!on && !w->property(kLifted).toBool())
        return;   // pinned by itself, not by us
    w->setProperty(kLifted, on);
    w->overrideWindowFlags(w->windowFlags().setFlag(Qt::WindowStaysOnTopHint, on));
    if (QWindow* handle = w->windowHandle())
        handle->setFlag(Qt::WindowStaysOnTopHint, on);
}

void MainWindow::applyAlwaysOnTop()
{
    const bool on = alwaysOnTopEffective();
    if (windowFlags().testFlag(Qt::WindowStaysOnTopHint) == on)
        return;   // widget flags mirror the native window, also before it exists
    // Widget flags without the reparent setWindowFlag() does (it hides the window)...
    overrideWindowFlags(windowFlags().setFlag(Qt::WindowStaysOnTopHint, on));
    // ...and the native window live: HWND_TOPMOST, NSModalPanelWindowLevel, _NET_WM_STATE_ABOVE
    if (QWindow* handle = windowHandle())
        handle->setFlag(Qt::WindowStaysOnTopHint, on);
    // Windows already open follow: up with the pin, back down without it
    for (QWidget* w : QApplication::topLevelWidgets()) {
        if (w != this && w->isVisible())
            liftAbovePinned(w, on);
    }
    logDebug(QStringLiteral("Main window always on top: %1").arg(on ? QStringLiteral("on") : QStringLiteral("off")));
}

void MainWindow::loadCoreWebServices()
{
    // the core's webservices.dat: what Edit Web Services edits, also on a remote core
    if (!m_ipc || !m_ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::ReadConfigFile);
    req.append(QString::fromLatin1(Ipc::ConfigFileName::WebServices));
    m_ipc->sendRequest(std::move(req), [](const Ipc::IpcMessage& resp) {
        if (!resp.isValid() || resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;   // older core or unreadable: the local file stays
        const QByteArray text = qUncompress(resp.fieldMap(1).value(QStringLiteral("text")).toByteArray());
        if (!text.isEmpty())
            WebServices::instance().setCoreText(QString::fromUtf8(text));
    });
}

void MainWindow::applyToolbarKeyTips()
{
    // the key in the tooltip, as context menus show theirs: extended controls only
    const bool show = thePrefs.showExtControls();
    for (auto it = m_toolbarActions.cbegin(); it != m_toolbarActions.cend(); ++it) {
        QAction* action = it.value();
        // Connect's text changes with the state: its default tooltip follows it
        if (it.key() == ToolbarButtonId::Connect)
            continue;
        const auto keys = action->property("mnemonicKeys").value<QKeySequence>();
        action->setToolTip(show && !keys.isEmpty()
            ? QStringLiteral("%1 (%2)").arg(action->iconText(), keys.toString(QKeySequence::NativeText))
            : QString());
    }
}

void MainWindow::updateNetworkPaneTexts()
{
    if (!m_statusEd2k || !m_statusKad || !m_statusEd3k)
        return;
    QStatusBar* sb = statusBar();
    const std::pair<QLabel*, const QString*> panes[] = {
        {m_statusEd2k, &m_ed2kPaneText}, {m_statusKad, &m_kadPaneText}, {m_statusEd3k, &m_ed3kPaneText}};
    // full states only while every info pane shows its whole text, else short names first (#350)
    int need = 0;
    for (QWidget* w : sb->findChildren<QWidget*>(Qt::FindDirectChildrenOnly)) {
        if (!w->isVisibleTo(sb))
            continue;
        need += 8;   // layout spacing, generous
        const auto it = std::ranges::find(panes, w, [](const auto& p) { return static_cast<QWidget*>(p.first); });
        if (it != std::end(panes)) {
            const QFontMetrics fm = it->first->fontMetrics();
            const int frame = it->first->sizeHint().width() - fm.horizontalAdvance(it->first->text());
            need += fm.horizontalAdvance(*it->second) + frame;
            continue;
        }
        // the message clips by design: only its minimum counts, whatever its length
        need += w == m_statusMsg ? w->minimumWidth()
                                 : std::max(w->minimumWidth(), std::min(w->sizeHint().width(), w->maximumWidth()));
    }
    // some slack before going back to full: the rates change width every second
    if (!m_networkPanesFull)
        need += sb->fontMetrics().averageCharWidth() * 6;
    const bool full = need <= sb->width();
    m_networkPanesFull = full;
    const QString names[] = {QStringLiteral("eD2K"), QStringLiteral("Kad"), QStringLiteral("ed3k")};
    for (std::size_t i = 0; i < std::size(panes); ++i) {
        const QString& text = full && !panes[i].second->isEmpty() ? *panes[i].second : names[i];
        if (panes[i].first->text() != text)
            panes[i].first->setText(text);
    }
}

} // namespace eMule
