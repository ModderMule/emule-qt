#include "pch.h"
#include "dialogs/FirstStartWizard.h"

#include "dialogs/LegacyImportPage.h"
#include "dialogs/PortChangeNotice.h"
#include "dialogs/PrefSaveNotice.h"
#include "dialogs/PortTest.h"
#include "dialogs/VpnPromo.h"
#include "dialogs/RouterPage.h"
#include "dialogs/PortMapStatusText.h"

#include "app/Ed2kSchemeHandler.h"
#include "app/IpcClient.h"
#include "app/UiState.h"
#include "IpcMessage.h"
#include "prefs/Preferences.h"
#include "utils/DialogSizing.h"
#include "utils/StringUtils.h"
#include "utils/Appearance.h"
#include "utils/Log.h"
#include "app/SkinIcons.h"

#include <QCheckBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QMovie>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStyle>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace eMule {

namespace {

// Speed list rows: what a row stands for, in the item's UserRole. >= 0 is a preset index.
constexpr int kRowKeep = -3;
constexpr int kRowRecommended = -2;
constexpr int kRowCustom = -1;

// Few pages, on purpose (2026-10): MFC CPShtWiz1 has seven (PShtWiz1.cpp:775-797) —
// nick, autoconnect, priorities, obfuscation and safe connect are left to Options.
// Import first: what it brings in shows on the pages after it.
constexpr int kPageImport = 0;
constexpr int kPagePorts = 1;
constexpr int kPageSpeed = 2;

// A limit in KiB/s as shown in the list; 0 = unlimited.
QString limitText(uint32 kib)
{
    return kib > 0 ? formatByteRate(quint64(kib) * 1024, 0) : FirstStartWizard::tr("Unlimited");
}

} // namespace

FirstStartWizard::FirstStartWizard(IpcClient* ipc, QWidget* parent, StartPage startPage)
    : FitDialog(parent)
    , m_ipc(ipc)
{
    setWindowTitle(tr("eMule First Runtime Wizard"));
    setWindowIcon(skinIcon(QStringLiteral(":/icons/Wizard.ico")));

    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 8);
    mainLayout->setSpacing(0);

    setupHeader();

    m_pages = new QStackedWidget(this);
    m_importPage = new LegacyImportPage(m_ipc, this);
    m_pages->addWidget(m_importPage);
    m_pages->addWidget(setupPortPage());
    m_pages->addWidget(setupSpeedPage());
    mainLayout->addWidget(m_pages, 1);

    setupButtons();

    // GUI's own copy first, so the pages are never empty; the daemon's answer replaces it.
    fillFromSettings(thePrefs.toIpcMap());
    requestDaemonSettings();

    showPage(startPage == StartPage::Speed   ? kPageSpeed
             : startPage == StartPage::Ports ? kPagePorts
                                             : kPageImport);
    // No Back, Next or Cancel while the core restarts for the import
    connect(m_importPage, &LegacyImportPage::busyChanged, this, [this](bool busy) {
        m_nextBtn->setEnabled(!busy);
        m_backBtn->setEnabled(!busy && m_pages->currentIndex() > firstPage());
        m_cancelBtn->setEnabled(!busy);
    });
    // Nothing to import from: the page is left out
    connect(m_importPage, &LegacyImportPage::searchFinished, this, [this](bool found) {
        if (found || m_importSkipped)
            return;
        m_importSkipped = true;
        if (m_pages->currentIndex() == kPageImport)
            showPage(kPagePorts);
        else
            m_backBtn->setEnabled(m_pages->currentIndex() > firstPage());
    });

    // Opens at the MFC wizard's size, but never smaller than its own explanatory text.
    DialogSizing::applySize(this, QSize(530, 460), QSize(530, 460));
}

// ---------------------------------------------------------------------------
// Header banner — white bar with bold title + donkey mascot
// ---------------------------------------------------------------------------

void FirstStartWizard::setupHeader()
{
    auto* header = new QWidget(this);
    header->setAutoFillBackground(true);
    auto pal = header->palette();
    pal.setColor(QPalette::Window, Qt::white);
    // fixed white bar (mascot GIF has white bg) → dark text, else dark mode draws light on white
    pal.setColor(QPalette::WindowText, Qt::black);
    pal.setColor(QPalette::Text, Qt::black);
    header->setPalette(pal);
    header->setFixedHeight(62);

    auto* headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(16, 8, 8, 8);

    auto* textLayout = new QVBoxLayout;
    m_titleLabel = new QLabel(header);
    auto titleFont = m_titleLabel->font();
    titleFont.setBold(true);
    titleFont.setPointSize(titleFont.pointSize() + 2);
    m_titleLabel->setFont(titleFont);

    m_subtitleLabel = new QLabel(header);
    m_subtitleLabel->setContentsMargins(16, 0, 0, 0);

    textLayout->addWidget(m_titleLabel);
    textLayout->addWidget(m_subtitleLabel);
    textLayout->addStretch();
    headerLayout->addLayout(textLayout, 1);

    // Donkey mascot GIF
    auto* mascotLabel = new QLabel(header);
    auto* movie = new QMovie(QStringLiteral(":/images/mule_wiz_hdr.gif"), {}, mascotLabel);
    mascotLabel->setMovie(movie);
    movie->start();
    headerLayout->addWidget(mascotLabel, 0, Qt::AlignRight | Qt::AlignVCenter);

    static_cast<QVBoxLayout*>(layout())->addWidget(header);

    // Separator line below header
    auto* line = new QFrame(this);
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Sunken);
    static_cast<QVBoxLayout*>(layout())->addWidget(line);
}

// ---------------------------------------------------------------------------
// Ports page — TCP/UDP ports + UPnP button + test, Kad / eD2K checkboxes
// ---------------------------------------------------------------------------

QWidget* FirstStartWizard::setupPortPage()
{
    auto* page = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(page);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    pageLayout->setSpacing(0);
    DialogSizing::enableHeightForWidth(page);

    auto* container = new QWidget(page);
    auto* vbox = new QVBoxLayout(container);
    vbox->setContentsMargins(16, 12, 16, 4);
    // Relays the wrapped height of the two paragraphs below up to the fixed dialog size.
    DialogSizing::enableHeightForWidth(container);

    m_portDescLabel = new QLabel(container);
    m_portDescLabel->setWordWrap(true);
    DialogSizing::enableHeightForWidth(m_portDescLabel);
    vbox->addWidget(m_portDescLabel);

    vbox->addSpacing(4);

    auto* changeLabel = new QLabel(
        tr("You can change the ports here while no network activities have started."),
        container);
    changeLabel->setWordWrap(true);
    DialogSizing::enableHeightForWidth(changeLabel);
    vbox->addWidget(changeLabel);

    vbox->addSpacing(8);

    // Port row: TCP + UDP + UPnP button
    auto* portRow = new QHBoxLayout;

    m_tcpLabel = new QLabel(tr("TCP:"), container);
    m_tcpPortSpin = new QSpinBox(container);
    m_tcpPortSpin->setRange(1, 65535);

    m_udpLabel = new QLabel(tr("UDP:"), container);
    m_udpPortSpin = new QSpinBox(container);
    m_udpPortSpin->setRange(1, 65535);

    m_upnpBtn = new QPushButton(tr("Use UPnP to Setup Ports"), container);

    portRow->addWidget(m_tcpLabel);
    portRow->addWidget(m_tcpPortSpin);
    portRow->addSpacing(12);
    portRow->addWidget(m_udpLabel);
    portRow->addWidget(m_udpPortSpin);
    portRow->addSpacing(16);
    portRow->addWidget(m_upnpBtn);
    portRow->addStretch();
    vbox->addLayout(portRow);

    // UPnP progress bar (hidden by default)
    m_upnpProgress = new QProgressBar(container);
    m_upnpProgress->setRange(0, 0); // indeterminate
    m_upnpProgress->setFixedHeight(16);
    m_upnpProgress->setVisible(false);
    vbox->addWidget(m_upnpProgress);

    // Result of the mapping; two lines reserved so the fixed-size dialog never clips it
    m_upnpStatus = new QLabel(container);
    m_upnpStatus->setObjectName(QStringLiteral("upnpStatus"));
    m_upnpStatus->setWordWrap(true);
    m_upnpStatus->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_upnpStatus->setMinimumHeight(2 * m_upnpStatus->fontMetrics().lineSpacing());
    vbox->addWidget(m_upnpStatus);

    // Safety net only: the daemon reports the outcome, see showPortMapStatus()
    m_upnpTimer = new QTimer(this);
    m_upnpTimer->setSingleShot(true);
    m_upnpTimer->setInterval(30000);
    connect(m_upnpTimer, &QTimer::timeout, this, &FirstStartWizard::onUPnPTimeout);
    if (m_ipc) {
        // Only while the button's request is open; later changes are not this dialog's news
        connect(m_ipc, &IpcClient::portMapStatusChanged, this, [this](const Ipc::IpcMessage& msg) {
            if (m_upnpTimer->isActive())
                showPortMapStatus(msg.fieldMap(0));
        });
    }

    connect(m_upnpBtn, &QPushButton::clicked, this, &FirstStartWizard::onUPnPSetup);

    // MFC IDC_STARTTEST / IDS_TESTINFO (PShtWiz1.cpp:417-439)
    auto* testRow = new QHBoxLayout;
    auto* testInfo = new QLabel(
        tr("Here you can test, if your TCP and UDP port can be connected to from remote. "
           "This success of this test is required for servers and clients to connect you. "
           "The TCP port have to succeed!"), container);
    testInfo->setWordWrap(true);
    DialogSizing::enableHeightForWidth(testInfo);
    m_portTestBtn = new QPushButton(tr("Test Ports"), container);
    m_portTestBtn->setObjectName(QStringLiteral("wizardPortTest"));
    connect(m_portTestBtn, &QPushButton::clicked, this, &FirstStartWizard::onPortTest);
    auto* routerBtn = new QPushButton(tr("Open Router"), container);
    routerBtn->setObjectName(QStringLiteral("wizardOpenRouter"));
    routerBtn->setToolTip(tr("Opens the web page of this computer's router, where ports are forwarded"));
    connect(routerBtn, &QPushButton::clicked, this, [this] { RouterPage::open(this); });
    auto* testButtons = new QVBoxLayout;
    testButtons->addWidget(m_portTestBtn);
    testButtons->addWidget(routerBtn);
    testButtons->addStretch();
    testRow->addWidget(testInfo, 1);
    testRow->addLayout(testButtons);
    vbox->addLayout(testRow);
    if (auto* vpn = VpnPromo::label(VpnPromo::Pitch::HighId, container)) {
        DialogSizing::enableHeightForWidth(vpn);
        vbox->addWidget(vpn);
    }

    pageLayout->addWidget(container);

    auto* separator = new QFrame(page);
    separator->setFrameShape(QFrame::HLine);
    separator->setFrameShadow(QFrame::Sunken);
    pageLayout->addWidget(separator);

    auto* group = new QGroupBox(tr("Choose which Network(s) you want to use"), page);
    auto* groupLayout = new QGridLayout(group);
    groupLayout->setContentsMargins(16, 8, 16, 8);
    groupLayout->setHorizontalSpacing(40);

    // MFC has Kad and eD2K; the others start on their own otherwise (#103)
    m_kadCheck = new QCheckBox(tr("Kad"), group);
    m_ed2kCheck = new QCheckBox(tr("eD2K"), group);
    m_usenetCheck = new QCheckBox(tr("Usenet"), group);
    m_usenetCheck->setToolTip(tr("Downloads from news servers (NZB); needs a Usenet provider account"));
    m_btCheck = new QCheckBox(tr("BitTorrent"), group);
    m_ed3kCheck = new QCheckBox(tr("ed3k"), group);
    m_ed3kCheck->setToolTip(tr("The ed3k network; also finds more sources for eD2K and BitTorrent downloads"));
    m_hosterCheck = new QCheckBox(tr("Hoster"), group);
    m_hosterCheck->setToolTip(
        tr("Downloads from file hoster links; runs on ed3k and fetches a Java runtime when none is found"));
    m_kadCheck->setObjectName(QStringLiteral("wizardKad"));
    m_ed2kCheck->setObjectName(QStringLiteral("wizardEd2k"));
    m_usenetCheck->setObjectName(QStringLiteral("wizardUsenet"));
    m_btCheck->setObjectName(QStringLiteral("wizardBt"));
    m_ed3kCheck->setObjectName(QStringLiteral("wizardEd3k"));
    m_hosterCheck->setObjectName(QStringLiteral("wizardHoster"));

    groupLayout->addWidget(m_kadCheck, 0, 0);
    groupLayout->addWidget(m_ed2kCheck, 0, 1);
    groupLayout->addWidget(m_usenetCheck, 0, 2);
    groupLayout->addWidget(m_btCheck, 1, 0);
    groupLayout->addWidget(m_ed3kCheck, 1, 1);
    groupLayout->addWidget(m_hosterCheck, 1, 2);
    groupLayout->setColumnStretch(3, 1);

    // hosters run on the ed3k node: no ed3k, no hosters
    connect(m_ed3kCheck, &QCheckBox::toggled, m_hosterCheck, &QWidget::setEnabled);

    auto* wrapper = new QWidget(page);
    auto* wrapperLayout = new QVBoxLayout(wrapper);
    wrapperLayout->setContentsMargins(16, 8, 16, 0);
    wrapperLayout->addWidget(group);
    wrapperLayout->addWidget(setupDesktopRow(wrapper));

#ifndef Q_OS_MACOS
    // macOS keeps the default app itself, nothing to take back on exit
    m_portableCheck = new QCheckBox(tr("Portable mode"), wrapper);
    m_portableCheck->setObjectName(QStringLiteral("wizardPortable"));
    m_portableCheck->setToolTip(tr("Opens the links and files chosen above only while eMule Qt is running. "
                                   "Their registration with the system is removed on exit."));
    m_portableCheck->setChecked(theUiState.portableMode());
    wrapperLayout->addWidget(m_portableCheck);
#endif

    // Same switch as Options > Display
    m_extControlsCheck = new QCheckBox(tr("Show more controls (advanced mode controls)"), wrapper);
    m_extControlsCheck->setObjectName(QStringLiteral("wizardExtControls"));
    m_extControlsCheck->setToolTip(
        tr("Shows advanced entries in context menus and extra details in lists."));
    wrapperLayout->addWidget(m_extControlsCheck);

    pageLayout->addWidget(wrapper);
    pageLayout->addStretch();
    return page;
}

// Asked here, before anything is claimed: the desktop is told on close (#111).
// Same switches as Options (General, BitTorrent, Usenet).
// One row, no frame: the wizard has to fit an 800x600 screen.
QWidget* FirstStartWizard::setupDesktopRow(QWidget* parent)
{
    auto* group = new QWidget(parent);
    auto* layout = new QHBoxLayout(group);
    layout->setContentsMargins(0, 6, 0, 0);
    layout->setSpacing(16);
    layout->addWidget(new QLabel(tr("Open with eMule Qt:"), group));

    m_assocEd2kCheck = new QCheckBox(tr("eD2K/ed3k links"), group);
    m_assocEd2kCheck->setToolTip(tr("ed2k:// and ed3k: links in the browser, .emulecollection files"));
    m_assocTorrentCheck = new QCheckBox(tr("Torrents"), group);
    m_assocTorrentCheck->setToolTip(tr(".torrent files and magnet: links"));
    m_assocNzbCheck = new QCheckBox(tr("NZB files"), group);
    m_assocNzbCheck->setToolTip(tr(".nzb files for Usenet"));
    m_assocEd2kCheck->setObjectName(QStringLiteral("wizardAssocEd2k"));
    m_assocTorrentCheck->setObjectName(QStringLiteral("wizardAssocTorrent"));
    m_assocNzbCheck->setObjectName(QStringLiteral("wizardAssocNzb"));

    layout->addWidget(m_assocEd2kCheck);
    layout->addWidget(m_assocTorrentCheck);
    layout->addWidget(m_assocNzbCheck);
#ifdef Q_OS_LINUX
    // a --config profile's entry would start the default profile: off unless chosen (#153)
    m_menuEntryCheck = new QCheckBox(tr("Menu entry"), group);
    m_menuEntryCheck->setToolTip(tr("Adds eMule Qt to the desktop's application menu"));
    m_menuEntryCheck->setObjectName(QStringLiteral("wizardMenuEntry"));
    m_menuEntryCheck->setChecked(theUiState.menuEntry().value_or(!isSecondaryProfile()));
    layout->addSpacing(16);
    layout->addWidget(m_menuEntryCheck);
#endif
    layout->addStretch();

#ifdef Q_OS_MACOS
    // the live default app: the system keeps the choice
    m_claimedTypes = gui::FileAssociation::claimedTypes();
    const gui::FileAssociation::FileTypes shown = m_claimedTypes;
#else
    gui::FileAssociation::FileTypes shown = savedFileTypes();
    // never chosen: on, as for the other two; a fresh --config profile claims nothing (#153)
    if (!theUiState.firstStartWizardDone() && isSecondaryProfile())
        shown = {};
    else if (!theUiState.firstStartWizardDone())
        shown.ed2k = theUiState.associateEd2kLinks().value_or(true);
#endif
    m_assocEd2kCheck->setChecked(shown.ed2k);
    m_assocTorrentCheck->setChecked(shown.torrent);
    m_assocNzbCheck->setChecked(shown.nzb);
    m_shownTypes = shown;

    // a network switched off claims nothing (#121)
    for (QCheckBox* net : {m_kadCheck, m_ed2kCheck, m_ed3kCheck, m_btCheck, m_usenetCheck})
        if (net)
            connect(net, &QCheckBox::toggled, this, &FirstStartWizard::syncFileTypeBoxes);
    return group;
}

// ---------------------------------------------------------------------------
// Page 2 — line type list (MFC connection wizard) + custom rates
// ---------------------------------------------------------------------------

QWidget* FirstStartWizard::setupSpeedPage()
{
    auto* page = new QWidget(this);
    auto* vbox = new QVBoxLayout(page);
    vbox->setContentsMargins(16, 12, 16, 4);
    DialogSizing::enableHeightForWidth(page);

    auto* descLabel = new QLabel(
        tr("Select your internet connection. eMule derives its download and upload "
           "limits from it, leaving room for your other applications. "
           "You can change the limits at any time in the Options."),
        page);
    descLabel->setWordWrap(true);
    DialogSizing::enableHeightForWidth(descLabel);
    vbox->addWidget(descLabel);

    m_speedList = new QTreeWidget(page);
    m_speedList->setRootIsDecorated(false);
    m_speedList->setUniformRowHeights(true);
    m_speedList->setHeaderLabels({tr("Type"), tr("Down"), tr("Up")});
    m_speedList->setColumnWidth(0, 230);
    m_speedList->setColumnWidth(1, 110);
    m_speedList->setMinimumHeight(170);

    const auto addRow = [this](const QString& name, int kind) {
        auto* item = new QTreeWidgetItem(m_speedList, {name});
        item->setData(0, Qt::UserRole, kind);
        return item;
    };
    m_keepItem = addRow(tr("Keep current settings"), kRowKeep);
    m_recommendedItem = addRow(tr("Unknown (recommended defaults)"), kRowRecommended);
    m_customItem = addRow(tr("Custom"), kRowCustom);
    m_customItem->setText(1, tr("(enter below)"));
    m_customItem->setText(2, tr("(enter below)"));

    const auto mbitText = [](double mbit) { return tr("%1 Mbit/s").arg(mbit); };
    for (int i = 0; i < static_cast<int>(kConnectionPresets.size()); ++i) {
        const auto& preset = kConnectionPresets[static_cast<size_t>(i)];
        auto* item = addRow(QString::fromLatin1(preset.name), i);
        item->setText(1, mbitText(preset.downMbit));
        item->setText(2, mbitText(preset.upMbit));
    }
    vbox->addWidget(m_speedList, 1);

    // Line rates over their limits, one grid so the four fields line up
    auto* rateGrid = new QGridLayout;
    rateGrid->setColumnMinimumWidth(2, 12);
    rateGrid->setColumnStretch(5, 1);
    const auto addField = [page, rateGrid](int row, int column, const QString& label, QWidget* field) {
        rateGrid->addWidget(new QLabel(label, page), row, column);
        rateGrid->addWidget(field, row, column + 1);
    };

    // Custom rates, as on the line's contract
    const auto makeSpin = [page] {
        auto* spin = new QDoubleSpinBox(page);
        spin->setRange(0.1, 100000.0);
        spin->setDecimals(1);
        spin->setSuffix(tr(" Mbit/s"));
        return spin;
    };
    m_customDownSpin = makeSpin();
    m_customUpSpin = makeSpin();
    addField(0, 0, tr("Download:"), m_customDownSpin);
    addField(0, 3, tr("Upload:"), m_customUpSpin);

    // Limits derived from the line; editable, 0 = unlimited
    const auto makeLimitSpin = [page] {
        auto* spin = new QSpinBox(page);
        spin->setRange(0, 100'000'000);
        spin->setSpecialValueText(tr("Unlimited"));
        spin->setSuffix(tr(" KB/s"));
        return spin;
    };
    m_limitDownSpin = makeLimitSpin();
    m_limitUpSpin = makeLimitSpin();
    m_limitDownSpin->setObjectName(QStringLiteral("limitDown"));
    m_limitUpSpin->setObjectName(QStringLiteral("limitUp"));
    addField(1, 0, tr("Download limit:"), m_limitDownSpin);
    addField(1, 3, tr("Upload limit:"), m_limitUpSpin);
    vbox->addLayout(rateGrid);

    connect(m_speedList, &QTreeWidget::currentItemChanged,
            this, &FirstStartWizard::onSpeedSelectionChanged);
    connect(m_customDownSpin, &QDoubleSpinBox::valueChanged,
            this, &FirstStartWizard::onCustomRateEdited);
    connect(m_customUpSpin, &QDoubleSpinBox::valueChanged,
            this, &FirstStartWizard::onCustomRateEdited);
    connect(m_limitDownSpin, &QSpinBox::valueChanged, this, &FirstStartWizard::onLimitEdited);
    connect(m_limitUpSpin, &QSpinBox::valueChanged, this, &FirstStartWizard::onLimitEdited);
    connect(m_speedList, &QTreeWidget::itemDoubleClicked, this, &FirstStartWizard::onNext);
    return page;
}

// ---------------------------------------------------------------------------
// Button row — Back, Next/Finish, Cancel, Help
// ---------------------------------------------------------------------------

void FirstStartWizard::setupButtons()
{
    auto* separator = new QFrame(this);
    separator->setFrameShape(QFrame::HLine);
    separator->setFrameShadow(QFrame::Sunken);
    static_cast<QVBoxLayout*>(layout())->addWidget(separator);

    auto* btnLayout = new QHBoxLayout;
    btnLayout->setContentsMargins(16, 8, 16, 0);

    m_backBtn = new QPushButton(tr("< Back"), this);

    m_nextBtn = new QPushButton(tr("Next >"), this);
    m_nextBtn->setDefault(true);

    m_cancelBtn = new QPushButton(tr("Cancel"), this);
    auto* cancelBtn = m_cancelBtn;
    auto* helpBtn = new QPushButton(tr("Help"), this);

    // Platform order, same style hint QDialogButtonBox follows (no Back/Next roles there).
    // Windows keeps MFC's Back Next | Cancel Help; macOS: Help | Cancel Back Next (QWizard
    // Mac style); GNOME: affirmative trailing; KDE: Help | Back Next Cancel
    switch (style()->styleHint(QStyle::SH_DialogButtonLayout, nullptr, this)) {
    case QDialogButtonBox::WinLayout:
        btnLayout->addStretch();
        btnLayout->addWidget(m_backBtn);
        btnLayout->addWidget(m_nextBtn);
        btnLayout->addSpacing(24);
        btnLayout->addWidget(cancelBtn);
        btnLayout->addWidget(helpBtn);
        break;
    case QDialogButtonBox::MacLayout:
    case QDialogButtonBox::GnomeLayout:
        btnLayout->addWidget(helpBtn);
        btnLayout->addStretch();
        btnLayout->addWidget(cancelBtn);
        btnLayout->addSpacing(12);
        btnLayout->addWidget(m_backBtn);
        btnLayout->addWidget(m_nextBtn);
        break;
    default:   // KDE, Android
        btnLayout->addWidget(helpBtn);
        btnLayout->addStretch();
        btnLayout->addWidget(m_backBtn);
        btnLayout->addWidget(m_nextBtn);
        btnLayout->addSpacing(12);
        btnLayout->addWidget(cancelBtn);
        break;
    }

    connect(m_backBtn, &QPushButton::clicked, this, &FirstStartWizard::onBack);
    connect(m_nextBtn, &QPushButton::clicked, this, &FirstStartWizard::onNext);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(helpBtn, &QPushButton::clicked, this, &FirstStartWizard::onHelp);

    static_cast<QVBoxLayout*>(layout())->addLayout(btnLayout);
}

void FirstStartWizard::showPage(int page)
{
    m_pages->setCurrentIndex(page);
    const bool speed = page == kPageSpeed;
    if (page == kPageImport) {
        m_titleLabel->setText(tr("Import"));
        m_subtitleLabel->setText(tr("From eMule or aMule"));
    } else {
        m_titleLabel->setText(speed ? tr("Connection Speed") : tr("Ports and Connection"));
        m_subtitleLabel->setText(speed ? tr("Bandwidth") : tr("Connection"));
    }
    m_backBtn->setEnabled(page > firstPage());
    m_nextBtn->setText(speed ? tr("Finish") : tr("Next >"));
}

// ---------------------------------------------------------------------------
// Current values — the daemon owns them; the GUI's copy is only the first paint
// ---------------------------------------------------------------------------

void FirstStartWizard::requestDaemonSettings()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    Ipc::IpcMessage req(Ipc::IpcMsgType::GetPreferences);
    // A dropped connection answers every pending callback with an invalid message.
    m_ipc->sendRequest(std::move(req), [self = QPointer<FirstStartWizard>(this)](
                                           const Ipc::IpcMessage& resp) {
        if (self && resp.isValid() && resp.fieldBool(0))
            self->fillFromSettings(resp.fieldMap(1));
    });
}

void FirstStartWizard::fillFromSettings(const QCborMap& prefs)
{
    const auto number = [&prefs](QLatin1StringView key) {
        return static_cast<uint32>(prefs.value(key).toInteger());
    };

    const auto tcpPort = number(QLatin1StringView("port"));
    const auto udpPort = number(QLatin1StringView("udpPort"));
    // a new config has one port for TCP, UDP and ed3k: one field, never split here
    m_portsJoined = m_portsJoined || tcpPort == 0 || (udpPort != 0 && udpPort == tcpPort);
    m_ed3kJoined = tcpPort == 0 || number(QLatin1StringView("ed3kUdpPort")) == tcpPort;
    m_tcpPortSpin->setValue(tcpPort > 0 ? static_cast<int>(tcpPort) : Preferences::randomSharedPort());
    // UDP 0 = off, set only in the config file: kept, not switched on behind the user's back
    m_udpOff = udpPort == 0 && !m_portsJoined;
    m_udpPortSpin->setValue(udpPort > 0 ? static_cast<int>(udpPort) : Preferences::randomUDPPort());
    showPortsJoined();
    m_udpPortSpin->setEnabled(!m_udpOff);
    m_udpPortSpin->setToolTip(m_udpOff ? tr("UDP is disabled in the config file (udpPort: 0)")
                                       : QString());

    // Kad runs over UDP: without it the box is off and greyed (MFC PShtWiz1.cpp:662-668)
    m_kadCheck->setEnabled(!m_udpOff);
    m_kadCheck->setChecked(!m_udpOff && prefs.value(QLatin1StringView("kadEnabled")).toBool());
    m_kadCheck->setToolTip(m_udpOff ? tr("Kad needs UDP, which is disabled in the config file")
                                    : QString());
    m_ed2kCheck->setChecked(prefs.value(QLatin1StringView("networkED2K")).toBool());
    m_usenetCheck->setChecked(prefs.value(QLatin1StringView("usenetEnabled")).toBool(false));
    m_btCheck->setChecked(prefs.value(QLatin1StringView("btEnabled")).toBool(true));
    m_ed3kCheck->setChecked(prefs.value(QLatin1StringView("ed3kEnabled")).toBool(true));
    m_hosterCheck->setChecked(prefs.value(QLatin1StringView("ed3kHosterEnabled")).toBool(true));
    m_hosterCheck->setEnabled(m_ed3kCheck->isChecked());
    m_extControlsCheck->setChecked(prefs.value(QLatin1StringView("showExtControls")).toBool(false));
    syncFileTypeBoxes();

    m_currentMaxConnections = number(QLatin1StringView("maxConnections"));
    m_current = {number(QLatin1StringView("maxGraphDownloadRate")),
                 number(QLatin1StringView("maxGraphUploadRate")),
                 number(QLatin1StringView("maxDownload")),
                 number(QLatin1StringView("maxUpload"))};

    m_keepItem->setText(1, limitText(m_current.maxDown));
    m_keepItem->setText(2, limitText(m_current.maxUp));
    const BandwidthSettings recommended = recommendedBandwidth();
    m_recommendedItem->setText(1, limitText(recommended.maxDown));
    m_recommendedItem->setText(2, limitText(recommended.maxUp));

    // An install still on the old shipped limits never tuned them: offer the new defaults.
    m_speedList->setCurrentItem(m_current == legacyDefaultBandwidth() ? m_recommendedItem
                                                                      : m_keepItem);
    onSpeedSelectionChanged();
}

// ---------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------

void FirstStartWizard::onBack()
{
    showPage(std::max(m_pages->currentIndex() - 1, firstPage()));
}

void FirstStartWizard::onNext()
{
    const int page = m_pages->currentIndex();
    if (page == kPageImport) {
        m_importPage->apply([self = QPointer<FirstStartWizard>(this)](bool ok, bool restarted) {
            if (!self || !ok)
                return;
            // The imported port (one for TCP, UDP and ed3k), networks and limits
            // fill the pages that follow
            if (restarted)
                self->requestDaemonSettings();
            self->showPage(kPagePorts);
        });
        return;
    }
    // Leaving the ports page, and at the end: at least one network
    if ((page == kPagePorts || page == kPageSpeed) && !networksValid())
        return;

    if (page < kPageSpeed)
        showPage(page + 1);
    else
        finish();
}

void FirstStartWizard::onSpeedSelectionChanged()
{
    const BandwidthSettings result = selectedBandwidth().value_or(m_current);

    // The fields follow the selected line; Custom keeps what they show.
    if (m_speedList->currentItem() != m_customItem) {
        const QSignalBlocker blockDown(m_customDownSpin);
        const QSignalBlocker blockUp(m_customUpSpin);
        m_customDownSpin->setValue(kiBToMbit(result.capDown));
        m_customUpSpin->setValue(kiBToMbit(result.capUp));
    }

    // A new line means new limits; a typed limit lasts until then.
    const QSignalBlocker blockDown(m_limitDownSpin);
    const QSignalBlocker blockUp(m_limitUpSpin);
    m_limitDownSpin->setValue(static_cast<int>(result.maxDown));
    m_limitUpSpin->setValue(static_cast<int>(result.maxUp));
    m_limitsEdited = false;
}

/// Typing a rate means the line is none of the listed ones.
void FirstStartWizard::onCustomRateEdited()
{
    if (m_speedList->currentItem() != m_customItem)
        m_speedList->setCurrentItem(m_customItem); // -> onSpeedSelectionChanged
    else
        onSpeedSelectionChanged();
}

void FirstStartWizard::showPortsJoined()
{
    m_udpLabel->setVisible(!m_portsJoined);
    m_udpPortSpin->setVisible(!m_portsJoined);
    m_tcpLabel->setText(m_portsJoined ? tr("TCP/UDP:") : tr("TCP:"));
    m_portDescLabel->setText(
        m_portsJoined
            ? tr("eMule uses one port number for TCP and UDP, for eD2K, Kad and ed3k. It must be free and "
                 "available for remote clients over both TCP and UDP. TCP is needed for the main "
                 "functionality of eMule; UDP for Kad (serverless network), ed3k and to reduce network "
                 "usage (Overhead).")
            : tr("eMule uses two ports for communication with servers and clients. "
                 "These ports must be free and available for remote clients. "
                 "The TCP port must be available to ensure the main functionality of eMule. "
                 "The UDP port is used for Kad (serverless network) and to reduce "
                 "network usage (Overhead)."));
}

int FirstStartWizard::udpPortValue() const
{
    if (m_portsJoined)
        return m_tcpPortSpin->value();
    return m_udpOff ? 0 : m_udpPortSpin->value();
}

void FirstStartWizard::onLimitEdited()
{
    m_limitsEdited = true;
}

// ---------------------------------------------------------------------------
// UPnP — enable UPnP and let the daemon handle port mapping
// ---------------------------------------------------------------------------

void FirstStartWizard::pushPorts(bool withUPnP, std::function<void(bool ok)> done)
{
    // What to put back: remembered once, before the first push
    if (m_portsBefore.isEmpty()) {
        m_portsBefore.insert(QStringLiteral("enableUPnP"), thePrefs.enableUPnP());
        m_portsBefore.insert(QStringLiteral("port"), thePrefs.port());
        m_portsBefore.insert(QStringLiteral("udpPort"), thePrefs.udpPort());
        m_portsBefore.insert(QStringLiteral("ed3kUdpPort"), thePrefs.ed3kUdpPort());
    }

    Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
    if (withUPnP) {
        req.append(QStringLiteral("enableUPnP"));
        req.append(true);
    }
    req.append(QStringLiteral("port"));
    req.append(static_cast<qint64>(m_tcpPortSpin->value()));
    req.append(QStringLiteral("udpPort"));
    req.append(static_cast<qint64>(udpPortValue()));
    if (m_ed3kJoined) {   // ed3k moves with the one port (§14.1)
        req.append(QStringLiteral("ed3kUdpPort"));
        req.append(static_cast<qint64>(m_tcpPortSpin->value()));
    }
    m_ipc->sendRequest(std::move(req), [self = QPointer<FirstStartWizard>(this), done = std::move(done)](
                                           const Ipc::IpcMessage& resp) {
        if (self)
            done(resp.isValid() && resp.fieldBool(0));
    });
}

void FirstStartWizard::onPortTest()
{
    const int tcp = m_tcpPortSpin->value();
    const int udp = udpPortValue();
    if (!m_ipc || !m_ipc->isConnected()) {
        PortTest::open(nullptr, this, tcp, udp);
        return;
    }
    // The core has to listen on the ports being tested (MFC rebinds first)
    pushPorts(/*withUPnP*/ false, [this, tcp, udp](bool) {
        PortTest::NetworkTest::run(m_ipc, this, m_portTestBtn, PortTest::Network::Ed2k, /*others*/ false,
                                   [this, tcp, udp] { PortTest::open(m_ipc, this, tcp, udp); });
    });
}

void FirstStartWizard::reject()
{
    // The core restarts for the import: closing now would leave it half done
    if (m_importPage && m_importPage->busy())
        return;
    // The ports only: a mapping that worked stays, as in MFC (PShtWiz1.cpp:821-829)
    if (!m_portsBefore.isEmpty() && m_ipc && m_ipc->isConnected()) {
        Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
        for (const char* key : {"port", "udpPort"}) {
            req.append(QString::fromLatin1(key));
            req.append(m_portsBefore.value(QLatin1StringView(key)).toInteger());
        }
        // 0 = not picked yet: nothing to put back
        if (const qint64 ed3k = m_portsBefore.value(QLatin1StringView("ed3kUdpPort")).toInteger(); ed3k != 0) {
            req.append(QStringLiteral("ed3kUdpPort"));
            req.append(ed3k);
        }
        m_ipc->sendRequest(std::move(req));
    }
    QDialog::reject();
}

void FirstStartWizard::onUPnPSetup()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        // No daemon to write preferences.yml for us, and nobody to ask the router
        m_upnpRequested = true;
        thePrefs.setEnableUPnP(true);
        thePrefs.save();
        endUPnPWait(tr("The ports are forwarded when the core starts."), false);
        return;
    }

    m_upnpBtn->setEnabled(false);
    m_upnpProgress->setVisible(true);
    showPortMapStatus({});   // pending
    m_upnpTimer->start();
    m_upnpRequested = true;

    // The daemon has started its mapper by the time it answers; a mapper that was
    // already running pushes nothing new, so ask for its state.
    pushPorts(/*withUPnP*/ true, [this](bool ok) {
        if (ok)
            requestPortMapStatus();
        else
            endUPnPWait(tr("The core did not accept the port settings."), true);
    });
}

void FirstStartWizard::onUPnPTimeout()
{
    endUPnPWait(tr("No answer from the core about port forwarding."), true);
}

void FirstStartWizard::showPortMapStatus(const QCborMap& info)
{
    const PortMapSummary summary = portMapStatusSummary(info);
    if (summary.outcome == PortMapOutcome::Pending) {
        m_upnpStatus->setPalette(QPalette());
        m_upnpStatus->setText(summary.text);
        return;
    }
    endUPnPWait(summary.text, summary.outcome == PortMapOutcome::Failed);
}

// ---------------------------------------------------------------------------
// Help — open project website
// ---------------------------------------------------------------------------

void FirstStartWizard::onHelp()
{
    QDesktopServices::openUrl(QUrl(QStringLiteral("https://emule-qt.org")));
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

bool FirstStartWizard::networksValid()
{
    // hosters alone do not count: they need ed3k
    if (m_kadCheck->isChecked() || m_ed2kCheck->isChecked() || m_usenetCheck->isChecked()
        || m_btCheck->isChecked() || m_ed3kCheck->isChecked())
        return true;

    showPage(kPagePorts);
    QMessageBox::warning(this, tr("Network"), tr("You must enable at least one network."));
    return false;
}

/// The limits the selected row stands for; nullopt = leave the bandwidth alone.
std::optional<BandwidthSettings> FirstStartWizard::selectedBandwidth() const
{
    const auto* item = m_speedList->currentItem();
    const int kind = item ? item->data(0, Qt::UserRole).toInt() : kRowKeep;
    switch (kind) {
    case kRowKeep:
        return std::nullopt;
    case kRowRecommended:
        return recommendedBandwidth();
    case kRowCustom:
        return limitsForLine(m_customDownSpin->value(), m_customUpSpin->value());
    default: {
        const auto& preset = kConnectionPresets[static_cast<size_t>(kind)];
        return limitsForLine(preset.downMbit, preset.upMbit);
    }
    }
}

/// The selected line with the typed limits on top; nullopt = leave the bandwidth alone.
std::optional<BandwidthSettings> FirstStartWizard::chosenBandwidth() const
{
    auto bandwidth = selectedBandwidth();
    if (!m_limitsEdited)
        return bandwidth;

    // "Keep current settings" with a typed limit keeps the capacity only
    BandwidthSettings s = bandwidth.value_or(m_current);
    s.maxDown = static_cast<uint32>(m_limitDownSpin->value());
    s.maxUp = static_cast<uint32>(m_limitUpSpin->value());
    // The upload limit is clamped to the capacity: a higher limit raises it
    s.capDown = std::max(s.capDown, s.maxDown);
    s.capUp = std::max(s.capUp, s.maxUp);
    return s;
}

/// Finish — the daemon writes preferences.yml; save here only when there is none.
void FirstStartWizard::finish()
{
    const auto tcpPort = static_cast<uint16>(m_tcpPortSpin->value());
    const auto udpPort = static_cast<uint16>(udpPortValue());
    const bool kadEnabled = m_kadCheck->isChecked();
    const bool ed2kEnabled = m_ed2kCheck->isChecked();
    const bool usenetEnabled = m_usenetCheck->isChecked();
    const bool btEnabled = m_btCheck->isChecked();
    const bool ed3kEnabled = m_ed3kCheck->isChecked();
    const bool hosterEnabled = m_hosterCheck->isChecked();
    const bool extControls = m_extControlsCheck->isChecked();
    const auto bandwidth = chosenBandwidth();

    m_applied.clear();
    m_applied.insert(QStringLiteral("port"), tcpPort);
    m_applied.insert(QStringLiteral("udpPort"), udpPort);
    if (m_ed3kJoined)
        m_applied.insert(QStringLiteral("ed3kUdpPort"), tcpPort);
    m_applied.insert(QStringLiteral("kadEnabled"), kadEnabled);
    m_applied.insert(QStringLiteral("networkED2K"), ed2kEnabled);
    m_applied.insert(QStringLiteral("usenetEnabled"), usenetEnabled);
    m_applied.insert(QStringLiteral("btEnabled"), btEnabled);
    m_applied.insert(QStringLiteral("ed3kEnabled"), ed3kEnabled);
    m_applied.insert(QStringLiteral("ed3kHosterEnabled"), hosterEnabled);
    m_applied.insert(QStringLiteral("showExtControls"), extControls);
    if (m_upnpRequested)
        m_applied.insert(QStringLiteral("enableUPnP"), true);
    if (bandwidth) {
        // Capacity before the limits: the upload limit is clamped to it.
        m_applied.insert(QStringLiteral("maxGraphDownloadRate"), bandwidth->capDown);
        m_applied.insert(QStringLiteral("maxGraphUploadRate"), bandwidth->capUp);
        m_applied.insert(QStringLiteral("maxDownload"), bandwidth->maxDown);
        m_applied.insert(QStringLiteral("maxUpload"), bandwidth->maxUp);
    }
    // A fast upload gets more connections, so its auto Kad buddy slots are not capped
    const uint32 maxConnections = bandwidth ? connectionsForLine(bandwidth->capUp, m_currentMaxConnections)
                                            : m_currentMaxConnections;
    const bool raiseConnections = maxConnections > m_currentMaxConnections;
    if (raiseConnections)
        m_applied.insert(QStringLiteral("maxConnections"), maxConnections);

    // GUI's in-memory copy, so this session reads what was just chosen
    thePrefs.setPort(tcpPort);
    thePrefs.setUdpPort(udpPort);
    if (m_ed3kJoined)
        thePrefs.setEd3kUdpPort(tcpPort);
    thePrefs.setKadEnabled(kadEnabled);
    thePrefs.setNetworkED2K(ed2kEnabled);
    thePrefs.setUsenetEnabled(usenetEnabled);
    thePrefs.setBtEnabled(btEnabled);
    thePrefs.setEd3kEnabled(ed3kEnabled);
    {
        Ed3kHosterPrefs hoster = thePrefs.ed3kHoster();
        hoster.enabled = hosterEnabled;
        thePrefs.setEd3kHoster(hoster);
    }
    thePrefs.setShowExtControls(extControls);
    if (bandwidth) {
        thePrefs.setMaxGraphDownloadRate(bandwidth->capDown);
        thePrefs.setMaxGraphUploadRate(bandwidth->capUp);
        thePrefs.setMaxDownload(bandwidth->maxDown);
        thePrefs.setMaxUpload(bandwidth->maxUp);
    }
    if (raiseConnections)
        thePrefs.setMaxConnections(static_cast<uint16>(maxConnections));

    if (m_ipc && m_ipc->isConnected()) {
        Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
        const auto send = [&req](const char* key, qint64 value) {
            req.append(QString::fromLatin1(key));
            req.append(value);
        };
        send("port", tcpPort);
        send("udpPort", udpPort);
        if (m_ed3kJoined)
            send("ed3kUdpPort", tcpPort);
        req.append(QStringLiteral("kadEnabled"));
        req.append(kadEnabled);
        req.append(QStringLiteral("networkED2K"));
        req.append(ed2kEnabled);
        req.append(QStringLiteral("usenetEnabled"));
        req.append(usenetEnabled);
        req.append(QStringLiteral("btEnabled"));
        req.append(btEnabled);
        req.append(QStringLiteral("ed3kEnabled"));
        req.append(ed3kEnabled);
        req.append(QStringLiteral("ed3kHosterEnabled"));
        req.append(hosterEnabled);
        req.append(QStringLiteral("showExtControls"));
        req.append(extControls);
        if (bandwidth) {
            send("maxGraphDownloadRate", bandwidth->capDown);
            send("maxGraphUploadRate", bandwidth->capUp);
            send("maxDownload", bandwidth->maxDown);
            send("maxUpload", bandwidth->maxUp);
        }
        if (raiseConnections)
            send("maxConnections", maxConnections);
        // The wizard is gone by the time this answers: the notice goes to its parent
        m_ipc->sendRequest(std::move(req), [parent = QPointer<QWidget>(parentWidget()),
                                            ipc = QPointer<IpcClient>(m_ipc)](
                                               const Ipc::IpcMessage& resp) {
            showPortChangeResult(parent, resp, [ipc] {
                if (ipc)
                    ipc->sendRestart();
            });
            showPrefSaveResult(parent, resp);
        });
    } else {
        thePrefs.save();
    }

    applyFileTypes();

    // Downloads of the old client only now: Cancel leaves them where they are
    if (m_importPage && !m_importSkipped)
        m_importPage->importDownloads();

    m_portsBefore = {};   // finished: nothing to take back
    accept();
}

void FirstStartWizard::applyFileTypes()
{
    // a greyed box (network off) keeps the choice: the network switch gates it (#121)
    const auto boxOr = [](const QCheckBox* box, bool kept) { return box->isEnabled() ? box->isChecked() : kept; };
    const gui::FileAssociation::FileTypes wanted{.nzb = boxOr(m_assocNzbCheck, m_shownTypes.nzb),
                                                 .torrent = boxOr(m_assocTorrentCheck, m_shownTypes.torrent),
                                                 .ed2k = boxOr(m_assocEd2kCheck, m_shownTypes.ed2k),
                                                 .dlc = m_shownTypes.dlc};   // not asked here: kept
#ifdef Q_OS_MACOS
    // only a change: LaunchServices may ask the user about each one
    if (wanted.nzb == m_claimedTypes.nzb && wanted.torrent == m_claimedTypes.torrent
        && wanted.ed2k == m_claimedTypes.ed2k)
        return;
    QString error;
    if (!gui::FileAssociation::applyFileTypes(wanted, error))
        logWarning(QStringLiteral("Could not update the file associations: %1").arg(error));
#else
    // stored only; MainWindow applies it once the wizard is closed
    theUiState.setAssociateNzbFiles(wanted.nzb);
    theUiState.setAssociateTorrentFiles(wanted.torrent);
    theUiState.setAssociateEd2kLinks(wanted.ed2k);
    theUiState.setPortableMode(m_portableCheck->isChecked());
#endif
    // stored only when changed: an unchosen one keeps its profile default
    if (m_menuEntryCheck
        && m_menuEntryCheck->isChecked() != theUiState.menuEntry().value_or(!isSecondaryProfile())) {
        theUiState.setMenuEntry(m_menuEntryCheck->isChecked());
        m_menuEntryTurnedOn = m_menuEntryCheck->isChecked();
    }
}

void FirstStartWizard::requestPortMapStatus()
{
    Ipc::IpcMessage req(Ipc::IpcMsgType::GetNetworkInfo);
    m_ipc->sendRequest(std::move(req), [self = QPointer<FirstStartWizard>(this)](
                                           const Ipc::IpcMessage& resp) {
        // Invalid = connection dropped; the timer reports that
        if (self && resp.isValid() && self->m_upnpTimer->isActive())
            self->showPortMapStatus(resp.fieldMap(1).value(QLatin1StringView("portmap")).toMap());
    });
}

void FirstStartWizard::endUPnPWait(const QString& text, bool failed)
{
    m_upnpTimer->stop();
    m_upnpProgress->setVisible(false);
    m_upnpBtn->setEnabled(true);

    // MFC switches the option on only when the mapping worked (PShtWiz1.cpp:399). It
    // was written with the request here, so a failure takes it back.
    if (failed && m_upnpRequested) {
        m_upnpRequested = false;
        const bool before = m_portsBefore.value(QLatin1StringView("enableUPnP")).toBool();
        if (!before && m_ipc && m_ipc->isConnected()) {
            Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
            req.append(QStringLiteral("enableUPnP"));
            req.append(false);
            m_ipc->sendRequest(std::move(req));
        }
    } else if (!failed && m_upnpRequested) {
        thePrefs.setEnableUPnP(true);
    }

    QPalette pal;
    if (failed)
        pal.setColor(QPalette::WindowText, roleColor(TextRole::Error));
    m_upnpStatus->setPalette(pal);
    m_upnpStatus->setText(text);
}

/// The file type boxes follow the network boxes: greyed and off while their network
/// is off, back to the first shown choice when it is switched on again (#121).
void FirstStartWizard::syncFileTypeBoxes()
{
    const auto sync = [](QCheckBox* box, bool networkOn, bool chosen) {
        if (!box || box->isEnabled() == networkOn)
            return;
        box->setEnabled(networkOn);
        box->setChecked(networkOn && chosen);
    };
    sync(m_assocNzbCheck, m_usenetCheck->isChecked(), m_shownTypes.nzb);
    sync(m_assocTorrentCheck, m_btCheck->isChecked(), m_shownTypes.torrent);
    sync(m_assocEd2kCheck, m_kadCheck->isChecked() || m_ed2kCheck->isChecked() || m_ed3kCheck->isChecked(),
         m_shownTypes.ed2k);
}

int FirstStartWizard::firstPage() const
{
    return m_importSkipped ? kPagePorts : kPageImport;
}

} // namespace eMule
