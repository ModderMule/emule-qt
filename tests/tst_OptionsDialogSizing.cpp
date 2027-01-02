/// @file tst_OptionsDialogSizing.cpp
/// @brief The Options window's height budget, and the sidebar↔page mapping under it.
///
/// The pages live in a QStackedWidget, and QStackedLayout::minimumSize() is the **maximum
/// over all of them** — including the seventeen that are not visible. So one page that
/// forgets its scroll area sets the minimum height of the whole window, on every
/// category. That is exactly what happened: the Usenet page grew a 19-row form and six
/// group boxes, ~1270 px of layout minimum, and the dialog started opening taller than
/// the screen. Nothing failed; it just got worse one row at a time.
///
/// The other half is the sidebar. It is grouped MorphXT-style now, so its display order
/// no longer matches the Page enum — and the enum is what `UiState::optionsLastPage()`
/// persists and what `--options N` accepts. Reordering it would silently repoint every
/// stored index, which is a bug that only shows up on somebody else's machine.
///
/// Being the one test that builds the real dialog, it also checks a few values the
/// offline load path puts on the pages.

#include "MockCore.h"
#include "app/IpcClient.h"
#include "app/UiState.h"
#include "controls/AccordionSidebar.h"
#include "dialogs/Ed3kOptionsPages.h"
#include "dialogs/FirstStartWizard.h"
#include "dialogs/OptionsDialog.h"
#include "dialogs/PhonePairDialog.h"
#include "dialogs/OptionsSearch.h"
#include "dialogs/PortChangeNotice.h"
#include "dialogs/PortMapStatusText.h"
#include "dialogs/PrefSaveNotice.h"
#include "utils/SliderSpeedTip.h"
#include "dialogs/AutomationPage.h"
#include "dialogs/UploadsPage.h"
#ifdef EMULE_HAVE_BITTORRENT
#include "dialogs/BtSecurityPage.h"
#endif
#include "IpcMessage.h"
#include "prefs/Preferences.h"
#include "prefs/Preferences.h"
#include "utils/ShareCheck.h"
#include "utils/DialogSizing.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCborMap>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScopeGuard>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QFontMetrics>
#include <QFormLayout>
#include <QFile>
#include <QFileDialog>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTabBar>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QListWidget>
#include <QCborArray>
#include <QTest>
#include <QTimer>
#include <QDoubleSpinBox>
#include <QTemporaryDir>
#include <QTreeView>
#include <QTreeWidget>

#include <memory>
#include "controls/FolderTreeModel.h"
#include "utils/SharedDirState.h"

#include <QSignalSpy>

#include <algorithm>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace eMule;

namespace {

/// What a page may cost. Generous on purpose: the point is to catch a page that never
/// got a scroll area at all, not to police layout by a few pixels.
constexpr int kPageBudget = 460;

/// The stack has every Page; without EMULE_HAVE_BITTORRENT the four BitTorrent slots are
/// empty and not in the sidebar. ed3k Credits/Selling are built but hidden for now, Feeds
/// is a slot only (a tab of Indexers/RSS) -- OptionsDialog hasPage
constexpr int kBuiltPages = int(OptionsDialog::PageCount);
#ifdef EMULE_HAVE_HOSTER_UPLOAD
constexpr int kNoUploadPage = 0;
#else
constexpr int kNoUploadPage = 1;   // Hoster Upload: empty slot without lockerup
#endif
#ifdef EMULE_HAVE_BITTORRENT
constexpr int kSidebarPages = kBuiltPages - 3 - kNoUploadPage;   // ed3k Credits + Selling, Feeds
#else
constexpr int kSidebarPages = kBuiltPages - 7 - kNoUploadPage;
#endif
/// A page the sidebar lists in this build.
constexpr bool listed(int page)
{
    if (page == OptionsDialog::PageEd3kCredits || page == OptionsDialog::PageEd3kSelling
        || page == OptionsDialog::PageFeeds)
        return false;
#ifndef EMULE_HAVE_HOSTER_UPLOAD
    if (page == OptionsDialog::PageEd3kHosterUpload)
        return false;
#endif
#ifdef EMULE_HAVE_BITTORRENT
    return true;
#else
    return page != OptionsDialog::PageBitTorrent && page != OptionsDialog::PageBtConnection
           && page != OptionsDialog::PageBtI2p && page != OptionsDialog::PageBtSecurity;
#endif
}

/// The window has to open on a laptop. 700 is the designed default in OptionsDialog's
/// constructor; a minimum above it means the default could not be honoured, which is
/// precisely the failure this file was written for.
constexpr int kDialogBudget = 700;

/// uistate.yml key of the options dialog size (RememberedSizeDialog)
const QString kSizeKey = QStringLiteral("OptionsDialog");

/// @p path's row once @p folders has loaded down to it; invalid on timeout or when only
/// a folder above it was found.
QPersistentModelIndex revealFolder(FolderTreeModel& folders, const QString& path)
{
    QSignalSpy revealed(&folders, &FolderTreeModel::revealed);
    folders.reveal(path);
    if (revealed.isEmpty() && !revealed.wait(30'000))
        return {};
    const QModelIndex idx = revealed.first().first().value<QModelIndex>();
    if (SharedDirState::dirKey(folders.filePath(idx)) != SharedDirState::dirKey(path))
        return {};
    return idx;
}

const char* pageName(int page)
{
    static const char* names[] = {
        "General", "Display", "Connection", "Proxy", "Server", "Directories", "Files",
        "Notifications", "Statistics", "IRC", "Messages", "Security", "Scheduler",
        "WebInterface", "Usenet", "Indexers", "Feeds", "Extended", "BitTorrent", "BtConnection",
        "Ed3k", "Ed3kConnection", "Ed3kCredits", "Ed3kHoster", "Ed3kNames", "Ed3kFilters",
        "Ed3kAutoCredits", "Ed3kSelling", "BtI2p", "Ed3kExtended", "Integrations", "UsenetExtended",
        "Uploads"};
    return (page >= 0 && page < int(std::size(names))) ? names[page] : "?";
}

QStackedWidget* stackOf(OptionsDialog& dlg)
{
    return dlg.findChild<QStackedWidget*>();
}

} // namespace

class TestOptionsDialogSizing : public QObject {
    Q_OBJECT

private slots:
    void everyPageStaysUnderBudget();
    void dialogFitsOnALaptop();
    void selectPageLandsOnTheMatchingStackIndex();
    void everyPageAppearsOnceInTheSidebar();
    void storedPageIsRestored();
    void outOfRangeStoredPageFallsBackToGeneral();
    void defaultSizeFitsTheScreen();
    void storedSizeIsRestored();
    void oversizedStoredSizeIsClampedToTheScreen();
    void undersizedStoredSizeGrowsToTheMinimum();
    void sizeIsRememberedOnClose();
    void breadcrumbNamesGroupAndPage();
    void searchFiltersPagesAndHighlights();
    void pairPhoneTakesRoomIdentities();
    void searchFindsSettingsTreeRows();
    void searchWithoutMatchKeepsEveryPage();
    void searchEnterStepsPagesNotOk();
    void searchTooltipOnlyAsFallback();
    void usenetPageHasAccountAndAdvancedTabs();

    // --- values loaded into the pages (offline: IpcClient nullptr) ---------
    void anUnlimitedLimitParksAtTheCapacity();
    void theLimitSlidersKeepTheRatio();
    void theIpcLogBoxShowsTheStoredValue();
    void anEmptiedLedgerUrlTakesTheDefault();
    void aLargeQueueSizeSurvivesTheSlider();
    void extendedPagePaddingAndSearchMethods();
    void theSlotTargetRateSurvivesTheSlider();
    void aLargeConnectionLimitSurvivesTheSpin();
    void extendedValuesComeFromThePrefsNotFallbacks();
    void generalPageControlsEnableApply();
    void editsWithoutACoreAreNotSavedButKept();
    void aReconnectNeverWipesTheCoresLists();
    void aFailedCoreSaveIsReported();
    void ratioNoteFollowsTheUpload();
    void generalPageShowsPortableMode();
    void certificateProcessMayOutliveTheDialog();
    void ussShowsTheLowestAllowedUploadSpeed();
    void schedulerActionsFollowMfc();
    void schedulerActionsSurviveSwitchingSchedules();

    // First start wizard: compiled into this binary anyway, and just as daemon-less.
    void theWizardShowsAllOfItsText();
    void theWizardOffersTheNewDefaultsToAnUntunedInstall();
    void theWizardLeavesTunedLimitsAndADisabledUdpPortAlone();
    void aWizardLineTypeBecomesCapacityAndLimits();
    void aFastUploadRaisesTheConnectionLimit();
    void theWizardRateFieldsFollowTheLineAndSwitchToCustom();
    void theWizardLimitFieldsFollowTheLineAndTakeAnEdit();
    void theWizardNeedsANetwork();
    void theWizardHasTwoSettingsPages();
    void theWizardTicksKadWhileUdpIsOn();
    void theWizardSetsAdvancedControls();
    void theWizardSwitchesEveryNetwork();
    void theWizardReportsTheRealPortMappingResult();
    void theWizardDoesNotWaitWithoutACore();
    void aPortChangeIsReportedAsItWasApplied();
    void onlyAPendingPortChangeOffersARestart();
    void defaultWidthShowsEveryTabTitle();
    void windowsDoesNotForceTheContentHeight();
    void theSharedDirTreeStartsAtTheMachineRoot();
    void ctrlClickSharesTheSubdirectories();
    void sharedDirsMenuSharesTheSubdirectories();
    void directoriesPageShowsFolderStatus();
    void shareWarningNamesAndCounts();
    void uploadsPageIsLeftAlignedAndMirrored();
    void btSecurityPageLoadsAndSaves();
    void automationPageLoadsAndSaves();
    void aMovedAddressAsksForTheSecretAgain();
    void previewSkipsGapsFollowsThePrefs();
};

/// On by default, under the player command
void TestOptionsDialogSizing::previewSkipsGapsFollowsThePrefs()
{
    const auto restore = qScopeGuard([] { thePrefs.setPreviewSkipsGaps(true); });
    const auto box = [](const OptionsDialog& dlg) -> QCheckBox* {
        const auto boxes = dlg.findChildren<QCheckBox*>();
        for (QCheckBox* b : boxes)
            if (b->text() == QLatin1String("Skip missing parts while no source is sending"))
                return b;
        return nullptr;
    };
    {
        OptionsDialog dlg(nullptr, nullptr);
        QVERIFY(box(dlg));
        QVERIFY(box(dlg)->isChecked());
    }
    thePrefs.setPreviewSkipsGaps(false);
    OptionsDialog dlg(nullptr, nullptr);
    QVERIFY(!box(dlg)->isChecked());
}

/// The regression this file exists for. Named per page, because "the dialog is too tall"
/// is not a finding anybody can act on.
void TestOptionsDialogSizing::everyPageStaysUnderBudget()
{
    OptionsDialog dlg(nullptr, nullptr);
    QStackedWidget* stack = stackOf(dlg);
    QVERIFY(stack);
    QCOMPARE(stack->count(), kBuiltPages);

    for (int page = 0; page < stack->count(); ++page) {
        const int minimum = stack->widget(page)->minimumSizeHint().height();
        QVERIFY2(minimum <= kPageBudget,
                 qPrintable(QStringLiteral("page %1 needs %2 px, budget is %3 — it is "
                                           "probably missing its ContentScrollArea")
                                .arg(QLatin1String(pageName(page)))
                                .arg(minimum)
                                .arg(kPageBudget)));
    }

    QVERIFY(stack->minimumSizeHint().height() <= kPageBudget);
}

void TestOptionsDialogSizing::dialogFitsOnALaptop()
{
    OptionsDialog dlg(nullptr, nullptr);
    QVERIFY2(dlg.minimumHeight() <= kDialogBudget,
             qPrintable(QStringLiteral("minimum height is %1").arg(dlg.minimumHeight())));
    // Name the widest page: "too wide" alone is not actionable
    QString widest;
    if (QStackedWidget* stack = stackOf(dlg)) {
        int most = 0;
        for (int page = 0; page < stack->count(); ++page) {
            // a page's scroll area carries the floor as minimumWidth
            const QWidget* w0 = stack->widget(page);
            const int w = std::max(w0->minimumWidth(), w0->minimumSizeHint().width());
            if (w > most) {
                most = w;
                widest = QStringLiteral("; widest page %1 needs %2 px")
                             .arg(QLatin1String(pageName(page))).arg(w);
            }
        }
    }
    QVERIFY2(dlg.minimumWidth() <= 800,
             qPrintable(QStringLiteral("minimum width is %1%2").arg(dlg.minimumWidth()).arg(widest)));
}

/// The sidebar carries Page values as opaque item ids, which is the whole reason the
/// grouping could change without touching the enum. If that identity breaks, every
/// caller of selectPage() silently opens the wrong page.
void TestOptionsDialogSizing::selectPageLandsOnTheMatchingStackIndex()
{
    OptionsDialog dlg(nullptr, nullptr);
    QStackedWidget* stack = stackOf(dlg);
    QVERIFY(stack);

    for (int page = 0; page < kBuiltPages; ++page) {
        if (!listed(page))
            continue;
        dlg.selectPage(page);
        QCOMPARE(stack->currentIndex(), page);
    }
}

/// A page added to the enum and to setupPages() but forgotten in the sidebar tables is
/// simply unreachable. There is a static_assert for it too; this catches the same thing
/// from the other side, after the tables have actually been walked.
void TestOptionsDialogSizing::everyPageAppearsOnceInTheSidebar()
{
    OptionsDialog dlg(nullptr, nullptr);
    auto* sidebar = dlg.findChild<AccordionSidebar*>();
    QVERIFY(sidebar);
    QCOMPARE(sidebar->itemCount(), kSidebarPages);

    QSet<int> seen;
    for (int page = 0; page < kBuiltPages; ++page) {
        if (!listed(page))
            continue;
        QVERIFY2(sidebar->setCurrentItemId(page), pageName(page));
        QCOMPARE(sidebar->currentItemId(), page);
        QVERIFY2(!seen.contains(page), pageName(page));
        seen.insert(page);
    }
}

/// The migration guard. uistate.yml holds a Page value written by an older build, so
/// reordering the enum would repoint it — this fails the moment somebody does.
void TestOptionsDialogSizing::storedPageIsRestored()
{
    theUiState.setOptionsLastPage(OptionsDialog::PageExtended);
    {
        OptionsDialog dlg(nullptr, nullptr);
        QCOMPARE(stackOf(dlg)->currentIndex(), int(OptionsDialog::PageExtended));
    }

    // the old Feeds page: Indexers/RSS on its RSS tab
    theUiState.setOptionsLastPage(OptionsDialog::PageFeeds);
    OptionsDialog dlg(nullptr, nullptr);
    QCOMPARE(stackOf(dlg)->currentIndex(), int(OptionsDialog::PageIndexers));
    auto* tabs = stackOf(dlg)->widget(OptionsDialog::PageIndexers)->findChild<QTabWidget*>();
    QVERIFY(tabs);
    QCOMPARE(tabs->currentIndex(), 1);
    theUiState.setOptionsLastPage(OptionsDialog::PageGeneral);
}

void TestOptionsDialogSizing::outOfRangeStoredPageFallsBackToGeneral()
{
    theUiState.setOptionsLastPage(999);
    OptionsDialog dlg(nullptr, nullptr);
    QCOMPARE(stackOf(dlg)->currentIndex(), int(OptionsDialog::PageGeneral));
    theUiState.setOptionsLastPage(OptionsDialog::PageGeneral);
}

/// Issue #10: the designed 800x700 was applied whatever the screen, so on a short one the
/// button row opened under the taskbar. The default has to fit like the minimum does.
void TestOptionsDialogSizing::defaultSizeFitsTheScreen()
{
    theUiState.setDialogSize(kSizeKey, {});
    OptionsDialog dlg(nullptr, nullptr);

    const QSize available = dlg.screen()->availableGeometry().size();
    QVERIFY2(dlg.width() < available.width() && dlg.height() < available.height(),
             qPrintable(QStringLiteral("opens at %1x%2 on a %3x%4 screen")
                            .arg(dlg.width()).arg(dlg.height())
                            .arg(available.width()).arg(available.height())));
    QVERIFY(dlg.width() >= dlg.minimumWidth());
    QVERIFY(dlg.height() >= dlg.minimumHeight());
}

void TestOptionsDialogSizing::storedSizeIsRestored()
{
    // offscreen without a font database (Windows): 12 px box glyphs, the dialog's
    // minimum then fills the test screen
    const QFontMetrics fm(QApplication::font());
    if (fm.horizontalAdvance(u'i') == fm.horizontalAdvance(u'W'))
        QSKIP("offscreen platform without real fonts");

    OptionsDialog probe(nullptr, nullptr);
    const QSize wanted = probe.minimumSize() + QSize(8, 40);
    QVERIFY2(wanted.width() < probe.screen()->availableGeometry().width() - 40
                 && wanted.height() < probe.screen()->availableGeometry().height() - 60,
             "test screen too small to tell a restored size from a clamped one");

    theUiState.setDialogSize(kSizeKey, wanted);
    OptionsDialog dlg(nullptr, nullptr);
    dlg.show();   // restored on the first show
    QCOMPARE(dlg.size(), wanted);
    theUiState.setDialogSize(kSizeKey, {});
}

/// A size remembered on a big monitor must not follow the user to a small one.
void TestOptionsDialogSizing::oversizedStoredSizeIsClampedToTheScreen()
{
    theUiState.setDialogSize(kSizeKey, QSize(5000, 5000));
    OptionsDialog dlg(nullptr, nullptr);
    dlg.show();

    const QSize available = dlg.screen()->availableGeometry().size();
    QVERIFY2(dlg.width() < available.width() && dlg.height() < available.height(),
             qPrintable(QStringLiteral("opens at %1x%2").arg(dlg.width()).arg(dlg.height())));
    theUiState.setDialogSize(kSizeKey, {});
}

void TestOptionsDialogSizing::undersizedStoredSizeGrowsToTheMinimum()
{
    theUiState.setDialogSize(kSizeKey, QSize(100, 100));
    OptionsDialog dlg(nullptr, nullptr);
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    QTest::qWait(0);   // growToContent() runs once laid out
    // large enough for its content: nothing scrolls. Not an unshown dialog's minimum:
    // that still has the buttons beside the pages, a wider (push button) layout gap
    QScrollArea* area = nullptr;
    for (auto* a : dlg.findChildren<QScrollArea*>(Qt::FindDirectChildrenOnly))
        if (a->widget() && a->widget()->findChild<QStackedWidget*>())
            area = a;
    QVERIFY(area);
    QVERIFY2(area->viewport()->width() >= area->widget()->minimumSizeHint().width(),
             qPrintable(QStringLiteral("viewport %1, content needs %2")
                            .arg(area->viewport()->width()).arg(area->widget()->minimumSizeHint().width())));
    QCOMPARE(area->verticalScrollBar()->maximum(), 0);
    // though the window itself may go smaller (#271)
    OptionsDialog probe(nullptr, nullptr);
    QVERIFY(dlg.minimumWidth() < probe.minimumWidth() && dlg.minimumHeight() < probe.minimumHeight());
    theUiState.setDialogSize(kSizeKey, {});
}

void TestOptionsDialogSizing::sizeIsRememberedOnClose()
{
    theUiState.setDialogSize(kSizeKey, {});
    QVERIFY(!theUiState.dialogSize(kSizeKey).isValid());

    OptionsDialog dlg(nullptr, nullptr);
    dlg.show();
    const QSize wanted = dlg.minimumSize() + QSize(8, 12);
    dlg.resize(wanted);
    dlg.reject();   // Cancel: the size is the user's even if the edits are not

    QCOMPARE(theUiState.dialogSize(kSizeKey), wanted);
    theUiState.setDialogSize(kSizeKey, {});
}

/// MorphXT's "Options -> Advanced options -> IRC" (PreferencesDlg.cpp:582).
void TestOptionsDialogSizing::breadcrumbNamesGroupAndPage()
{
    OptionsDialog dlg(nullptr, nullptr);
    dlg.selectPage(OptionsDialog::PageIRC);
    QVERIFY2(dlg.windowTitle().contains(QStringLiteral("IRC")),
             qPrintable(dlg.windowTitle()));
    QVERIFY2(dlg.windowTitle().contains(QStringLiteral("Advanced")),
             qPrintable(dlg.windowTitle()));
}

/// Usenet and Usenet > Extended split by scope, not by difficulty: the Usenet page owns
/// the server table and *every* field belonging to the selected server, Extended owns
/// only settings that apply to the whole engine. Put a per-account field on Extended and
/// it sits on a page with no account chooser, where it reads as global.
void TestOptionsDialogSizing::usenetPageHasAccountAndAdvancedTabs()
{
    OptionsDialog dlg(nullptr, nullptr);
    dlg.selectPage(OptionsDialog::PageUsenet);

    // By object name, because the titles are tr()'d and a translated build would
    // otherwise pass this test by finding nothing at all.
    const auto perAccountGroups = [](QWidget* page) {
        int found = 0;
        for (const QWidget* w : page->findChildren<QWidget*>())
            found += w->objectName().startsWith(QStringLiteral("usenetAccount")) ? 1 : 0;
        return found;
    };
    QWidget* account = stackOf(dlg)->widget(OptionsDialog::PageUsenet);
    QWidget* extended = stackOf(dlg)->widget(OptionsDialog::PageUsenetExtended);
    QCOMPARE(perAccountGroups(account), 2);
    QCOMPARE(perAccountGroups(extended), 0);
    QVERIFY(!account->findChild<QTabWidget*>());

    // Both pages are built up front: the first commit must not write defaults over the
    // global settings just because Extended was never opened.
    QVERIFY(extended->findChildren<QWidget*>().size() > 5);
}

/// An unlimited limit left the slider at its floor of 1, so ticking the box and pressing
/// OK throttled transfers to 1 KB/s. MFC parks it at the capacity (PPgConnection.cpp:177-184).
void TestOptionsDialogSizing::anUnlimitedLimitParksAtTheCapacity()
{
    thePrefs.setMaxGraphDownloadRate(300);
    thePrefs.setMaxDownload(0);
    OptionsDialog dlg(nullptr, nullptr);

    const auto sliders =
        stackOf(dlg)->widget(OptionsDialog::PageConnection)->findChildren<QSlider*>();
    QCOMPARE(sliders.size(), 3);   // download, upload, slot rate
    QSlider* down = sliders.front();
    QVERIFY(!down->isEnabled());
    QCOMPARE(down->value(), 300);

    bool labelShowsIt = false;
    for (const QLabel* l : down->parentWidget()->findChildren<QLabel*>())
        labelShowsIt |= l->text() == QStringLiteral("300 KB/s");
    QVERIFY(labelShowsIt);
}

/// UL:DL ratio while sliding: 10x from 20 KB/s upload.
void TestOptionsDialogSizing::theLimitSlidersKeepTheRatio()
{
    thePrefs.setMaxGraphDownloadRate(5000);
    thePrefs.setMaxGraphUploadRate(200);
    thePrefs.setMaxDownload(500);
    thePrefs.setMaxUpload(50);
    OptionsDialog dlg(nullptr, nullptr);

    const auto sliders =
        stackOf(dlg)->widget(OptionsDialog::PageConnection)->findChildren<QSlider*>();
    QCOMPARE(sliders.size(), 3);
    QSlider* down = sliders[0];
    QSlider* up = sliders[1];
    QCOMPARE(down->value(), 500);
    QCOMPARE(up->value(), 50);

    down->setValue(900);      // pushes the upload up
    QCOMPARE(up->value(), 90);
    QCOMPARE(down->value(), 900);
    down->setValue(5000);     // the line's upload ends it
    QCOMPARE(up->value(), 200);
    QCOMPARE(down->value(), 2000);
    up->setValue(30);         // pulls the download down
    QCOMPARE(down->value(), 300);

    thePrefs.setMaxDownload(0);
    thePrefs.setMaxUpload(0);
}

/// The box was read from GetPreferences, which never carried the key, so it opened
/// unticked and the next OK switched the IPC log tab off.
void TestOptionsDialogSizing::theIpcLogBoxShowsTheStoredValue()
{
    thePrefs.setEnableIpcLog(true);
    OptionsDialog dlg(nullptr, nullptr);

    QCheckBox* box = nullptr;
    for (QCheckBox* c : dlg.findChildren<QCheckBox*>())
        if (c->text() == QStringLiteral("Enable IPC log tab"))
            box = c;
    QVERIFY(box);
    QVERIFY(box->isChecked());
    thePrefs.setEnableIpcLog(false);
}

/// OK/Apply (validate) with no ledger URL: the built-in one again, not with another ledger.
void TestOptionsDialogSizing::anEmptiedLedgerUrlTakesTheDefault()
{
    QWidget host;
    Ed3kOptionsPages pages(nullptr, &host);
    auto* rpc = host.findChild<QPlainTextEdit*>(QStringLiteral("ed3kCreditRpc"));
    QVERIFY(rpc);
    const auto after = [&](const QString& chain, const QString& contract, const QString& url) {
        QCborMap p;
        p.insert(QStringLiteral("ed3kCreditChainId"), chain);
        p.insert(QStringLiteral("ed3kCreditContract"), contract);
        pages.load(p);
        rpc->setPlainText(url);
        return pages.validate() ? rpc->toPlainText() : QStringLiteral("invalid");
    };
    const QString ours = Ed3kCreditPrefs::kPublicRpc;
    const QString chain = QString::number(Ed3kCreditPrefs::kPublicChainId);
    const QString contract = Ed3kCreditPrefs::kPublicContract;
    const QString other = QStringLiteral("0x5fbdb2315678afecb367f032d93f642f64180aa3");
    const QString own = QStringLiteral("https://example.org/rpc");
    QCOMPARE(after(chain, contract, {}), ours);
    QCOMPARE(after(chain, contract, QStringLiteral(" \n ")), ours);
    QCOMPARE(after(chain, contract, own), own);
    QCOMPARE(after({}, {}, {}), ours);
    QCOMPARE(after(QStringLiteral("31337"), other, {}), QString());
}

/// The slider stopped at 30 000, so a larger stored queue was cut down by the next OK.
/// MFC IDS_DYNUP_MINUPLOAD: the core has honoured the value all along, the page had
/// no control for it.
void TestOptionsDialogSizing::ussShowsTheLowestAllowedUploadSpeed()
{
    const uint32 saved = thePrefs.minUpload();
    thePrefs.setMinUpload(17);
    OptionsDialog dlg(nullptr, nullptr);
    auto* spin = dlg.findChild<QSpinBox*>(QStringLiteral("dynUpMinUpload"));
    QVERIFY(spin);
    QCOMPARE(spin->value(), 17);
    QCOMPARE(spin->minimum(), 1);
    thePrefs.setMinUpload(saved);
}

/// MFC PPgScheduler.cpp:340-415: sixteen actions at most, and a category action is
/// given its category from a submenu instead of a typed number.
void TestOptionsDialogSizing::schedulerActionsFollowMfc()
{
    OptionsDialog dlg(nullptr, nullptr);
    auto* table = dlg.findChild<QTreeWidget*>(QStringLiteral("schedActions"));
    QVERIFY(table);

    QStringList entries;
    bool addEnabled = false;
    QAction* allCategories = nullptr;
    dlg.m_schedMenuHook = [&](QMenu* menu) {
        entries.clear();
        allCategories = nullptr;
        for (QAction* a : menu->actions()) {
            entries << a->text();
            if (a->text() == QStringLiteral("Add"))
                addEnabled = a->menu()->isEnabled();
            if (a->text() == QStringLiteral("Select category")) {
                for (QAction* c : a->menu()->actions())
                    if (c->text() == QStringLiteral("All"))
                        allCategories = c;
            }
        }
        if (allCategories)
            allCategories->trigger();
    };
    const auto openMenu = [&] { emit table->customContextMenuRequested(QPoint(1, 1)); };

    // A rate action: edited through the prompt.
    auto* limit = new QTreeWidgetItem(table, {QStringLiteral("Upload Limit"), QStringLiteral("10")});
    limit->setData(0, Qt::UserRole, 1);
    table->setCurrentItem(limit);
    openMenu();
    QVERIFY(addEnabled);
    QVERIFY(entries.contains(QStringLiteral("Edit Value")));
    QVERIFY(!entries.contains(QStringLiteral("Select category")));

    // A category action: a submenu, no free-text edit; "All" is -1.
    auto* stop = new QTreeWidgetItem(table, {QStringLiteral("Stop Category"), QString()});
    stop->setData(0, Qt::UserRole, 6);
    table->setCurrentItem(stop);
    openMenu();
    QVERIFY(entries.contains(QStringLiteral("Select category")));
    QVERIFY(!entries.contains(QStringLiteral("Edit Value")));
    QCOMPARE(stop->text(1), QStringLiteral("-1"));

    // Other networks: a submenu each; a pause takes no value
    QStringList usenet;
    QStringList bt;
    dlg.m_schedMenuHook = [&](QMenu* menu) {
        entries.clear();
        for (QAction* a : menu->actions()) {
            entries << a->text();
            if (a->text() != QStringLiteral("Add"))
                continue;
            for (QAction* sub : a->menu()->actions()) {
                if (sub->text() == QStringLiteral("Usenet"))
                    for (QAction* u : sub->menu()->actions())
                        usenet << u->text();
                if (sub->text() == QStringLiteral("BitTorrent"))
                    for (QAction* b : sub->menu()->actions()) {
                        bt << b->text();
                        if (b->text() == QStringLiteral("Pause"))
                            b->trigger();
                    }
            }
        }
    };
    openMenu();
    QVERIFY(usenet.contains(QStringLiteral("Pause")) && usenet.contains(QStringLiteral("Download Limit"))
            && usenet.contains(QStringLiteral("Pause Category")));
    QVERIFY(bt.contains(QStringLiteral("Resume")) && bt.contains(QStringLiteral("Upload Limit")));
    QTreeWidgetItem* btPause = table->currentItem();
    QCOMPARE(btPause->text(0), QStringLiteral("BitTorrent: Pause"));
    QCOMPARE(btPause->data(0, Qt::UserRole).toInt(), 37);
    dlg.m_schedMenuHook = [&](QMenu* menu) {
        entries.clear();
        for (QAction* a : menu->actions())
            entries << a->text();
    };
    openMenu();
    QVERIFY(!entries.contains(QStringLiteral("Edit Value")));
    QVERIFY(!entries.contains(QStringLiteral("Select category")));

    // The sixteenth is the last.
    dlg.m_schedMenuHook = [&](QMenu* menu) {
        for (QAction* a : menu->actions())
            if (a->text() == QStringLiteral("Add"))
                addEnabled = a->menu()->isEnabled();
    };
    while (table->topLevelItemCount() < 16) {
        auto* filler = new QTreeWidgetItem(table, {QStringLiteral("Source Limit"), QStringLiteral("1")});
        filler->setData(0, Qt::UserRole, 3);
    }
    openMenu();
    QVERIFY(!addEnabled);
}

/// SomeSupport/eMule#3: an action added from the menu was kept only by the
/// schedule's own Apply; picking another schedule threw it away.
void TestOptionsDialogSizing::schedulerActionsSurviveSwitchingSchedules()
{
    OptionsDialog dlg(nullptr, nullptr);
    auto* schedules = dlg.findChild<QTreeWidget*>(QStringLiteral("schedTable"));
    auto* actions = dlg.findChild<QTreeWidget*>(QStringLiteral("schedActions"));
    auto* newBtn = dlg.findChild<QPushButton*>(QStringLiteral("schedNew"));
    QVERIFY(schedules && actions && newBtn);
    newBtn->click();
    newBtn->click();
    QCOMPARE(schedules->topLevelItemCount(), 2);

    // Add "Stop Category" (no value prompt) to the first schedule
    dlg.m_schedMenuHook = [](QMenu* menu) {
        for (QAction* a : menu->actions())
            if (a->text() == QStringLiteral("Add"))
                for (QAction* sub : a->menu()->actions())
                    if (sub->text() == QStringLiteral("Stop Category"))
                        sub->trigger();
    };
    schedules->setCurrentItem(schedules->topLevelItem(0));
    QCOMPARE(actions->topLevelItemCount(), 0);
    emit actions->customContextMenuRequested(QPoint(1, 1));
    QCOMPARE(actions->topLevelItemCount(), 1);

    schedules->setCurrentItem(schedules->topLevelItem(1));
    QCOMPARE(actions->topLevelItemCount(), 0);
    schedules->setCurrentItem(schedules->topLevelItem(0));
    QCOMPARE(actions->topLevelItemCount(), 1);
    QCOMPARE(actions->topLevelItem(0)->text(0), QStringLiteral("Stop Category"));

    // Remove sticks the same way
    dlg.m_schedMenuHook = [](QMenu* menu) {
        for (QAction* a : menu->actions())
            if (a->text() == QStringLiteral("Remove"))
                a->trigger();
    };
    actions->setCurrentItem(actions->topLevelItem(0));
    emit actions->customContextMenuRequested(QPoint(1, 1));
    schedules->setCurrentItem(schedules->topLevelItem(1));
    schedules->setCurrentItem(schedules->topLevelItem(0));
    QCOMPARE(actions->topLevelItemCount(), 0);
}

void TestOptionsDialogSizing::aLargeQueueSizeSurvivesTheSlider()
{
    thePrefs.setQueueSize(42'000);
    OptionsDialog dlg(nullptr, nullptr);

    QSlider* queue = nullptr;
    for (QSlider* s : stackOf(dlg)->widget(OptionsDialog::PageExtended)->findChildren<QSlider*>())
        if (s->maximum() == 500)   // ×100
            queue = s;
    QVERIFY(queue);
    QCOMPARE(queue->minimum(), 20);
    QCOMPARE(queue->value(), 420);
    thePrefs.setQueueSize(5000);
}

/// Extended: no handshake padding row (YAML only); the Search page's methods load, one always stays.
void TestOptionsDialogSizing::extendedPagePaddingAndSearchMethods()
{
    theUiState.setHiddenSearchMethods({0, 5});
    const auto restore = qScopeGuard([] { theUiState.setHiddenSearchMethods({}); });
    OptionsDialog dlg(nullptr, nullptr);
    const QWidget* page = stackOf(dlg)->widget(OptionsDialog::PageExtended);
    QVERIFY(!dlg.findChild<QSpinBox*>(QStringLiteral("cryptPadding")));

    QList<QCheckBox*> checks;
    for (int id : {0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12}) {
        auto* check = page->findChild<QCheckBox*>(QStringLiteral("searchMethod%1").arg(id));
        QVERIFY(check);
        QCOMPARE(check->isChecked(), id != 0 && id != 5);
        checks.append(check);
    }
    for (QCheckBox* check : checks)
        if (check->isChecked())
            check->click();
    QCOMPARE(std::ranges::count_if(checks, &QCheckBox::isChecked), 1);
}

/// Unchecked = automatic (0); a stored rate ticks the box and lands on the slider.
void TestOptionsDialogSizing::theSlotTargetRateSurvivesTheSlider()
{
    const auto slotSlider = [](OptionsDialog& dlg) -> QSlider* {
        for (QSlider* s : stackOf(dlg)->widget(OptionsDialog::PageConnection)->findChildren<QSlider*>())
            if (s->minimum() == 12)   // KiB/s, kMinUploadSlotTargetRate
                return s;
        return nullptr;
    };

    thePrefs.setUploadSlotTargetRate(0);
    {
        OptionsDialog dlg(nullptr, nullptr);
        QSlider* slider = slotSlider(dlg);
        QVERIFY(slider);
        QCOMPARE(slider->maximum(), 384);
        QVERIFY(!slider->isEnabled());
    }

    thePrefs.setUploadSlotTargetRate(200);
    {
        OptionsDialog dlg(nullptr, nullptr);
        QSlider* slider = slotSlider(dlg);
        QVERIFY(slider);
        QVERIFY(slider->isEnabled());
        QCOMPARE(slider->value(), 200);
    }

    // a 500 Mbit/s line: up to 1024
    const uint32 savedLimit = thePrefs.maxUpload();
    const uint32 savedCapacity = thePrefs.maxGraphUploadRate();
    const auto restore = qScopeGuard([&] {
        thePrefs.setMaxGraphUploadRate(savedCapacity);
        thePrefs.setMaxUpload(savedLimit);
        thePrefs.setUploadSlotTargetRate(0);
    });
    thePrefs.setMaxGraphUploadRate(Preferences::kFastUploadLineKB);
    thePrefs.setMaxUpload(Preferences::kFastUploadLineKB);
    thePrefs.setUploadSlotTargetRate(1000);
    {
        OptionsDialog dlg(nullptr, nullptr);
        QSlider* slider = slotSlider(dlg);
        QVERIFY(slider);
        QCOMPARE(slider->maximum(), 1024);
        QCOMPARE(slider->value(), 1000);
    }
}

/// The spin stopped at 10 000, so a larger stored connection limit was cut down by
/// the next OK -- the same failure the queue-size slider had.
void TestOptionsDialogSizing::aLargeConnectionLimitSurvivesTheSpin()
{
    // The two port spins on this page also stop at 65535, so match on the value too.
    thePrefs.setPort(4662);
    thePrefs.setUdpPort(4672);
    thePrefs.setMaxConnections(20'000);
    OptionsDialog dlg(nullptr, nullptr);

    QSpinBox* conns = nullptr;
    for (QSpinBox* s : stackOf(dlg)->widget(OptionsDialog::PageConnection)->findChildren<QSpinBox*>())
        if (s->maximum() == 65535 && s->value() == 20'000)
            conns = s;
    QVERIFY(conns);
    QCOMPARE(conns->minimum(), 1);
    thePrefs.setMaxConnections(500);
}

/// The offline map stopped after the Files page, so everything later loaded hardcoded
/// fallbacks — a 240 KB file buffer, 20 connections per 5 s — and the next OK saved them.
void TestOptionsDialogSizing::extendedValuesComeFromThePrefsNotFallbacks()
{
    thePrefs.setMaxConsPerFive(37);
    thePrefs.setFileBufferSize(64 * 16384);
    OptionsDialog dlg(nullptr, nullptr);
    const QWidget* page = stackOf(dlg)->widget(OptionsDialog::PageExtended);

    bool spinShowsIt = false;
    for (const QSpinBox* s : page->findChildren<QSpinBox*>())
        spinShowsIt |= s->maximum() == 50 && s->value() == 37;   // capped at the core's clamp
    QVERIFY(spinShowsIt);

    bool sliderShowsIt = false;
    for (const QSlider* s : page->findChildren<QSlider*>())
        sliderShowsIt |= s->maximum() == 4096 && s->value() == 64;
    QVERIFY(sliderShowsIt);
}

/// Six General-page controls never called markDirty, so changing only them left Apply grey.
// openssl runs beside the dialog: one at a time, and closing the dialog waits for nothing
void TestOptionsDialogSizing::certificateProcessMayOutliveTheDialog()
{
#ifdef Q_OS_WIN
    QSKIP("needs a shell script as openssl");
#else
    QTemporaryDir bin;
    const QString script = bin.filePath(QStringLiteral("openssl"));
    const QString started = bin.filePath(QStringLiteral("started"));
    const QString ended = bin.filePath(QStringLiteral("ended"));
    {
        QFile f(script);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QStringLiteral("#!/bin/sh\necho x > '%1'\nsleep 1\necho x > '%2'\n").arg(started, ended).toUtf8());
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
    const QByteArray path = qgetenv("PATH");
    qputenv("PATH", QByteArray(bin.path().toUtf8() + ':' + path));
    const auto restore = qScopeGuard([&path] {
        qputenv("PATH", path);
        QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, false);
    });
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);

    auto dialog = std::make_unique<OptionsDialog>(nullptr, nullptr, nullptr);
    QPushButton* create = nullptr;
    for (auto* b : dialog->findChildren<QPushButton*>())
        if (b->text() == OptionsDialog::tr("Create new certificate"))
            create = b;
    QCheckBox* https = nullptr;
    QCheckBox* rest = nullptr;
    for (auto* c : dialog->findChildren<QCheckBox*>()) {
        if (c->text() == OptionsDialog::tr("Use HTTPS"))
            https = c;
        if (c->text().contains(QStringLiteral("REST")))
            rest = c;
    }
    QVERIFY(create && https && rest);
    rest->setChecked(true);
    https->setChecked(true);
    QVERIFY(create->isEnabled());

    QTimer::singleShot(0, dialog.get(), [&] {
        auto* pick = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
        QVERIFY(pick);
        pick->selectFile(bin.filePath(QStringLiteral("web.pem")));
        QMetaObject::invokeMethod(pick, "accept");
    });
    create->click();
    QTRY_VERIFY(QFile::exists(started));
    QVERIFY(!create->isEnabled());
    https->setChecked(false);
    https->setChecked(true);
    QVERIFY2(!create->isEnabled(), "a second openssl over the same files");

    dialog.reset();   // was: killed openssl, and its finished() ran in the half-destroyed dialog
    QTRY_VERIFY(QFile::exists(ended));
#endif
}

void TestOptionsDialogSizing::generalPageControlsEnableApply()
{
    const auto applyOf = [](OptionsDialog& dlg) {
        QPushButton* apply = nullptr;
        for (QPushButton* b : dlg.findChildren<QPushButton*>())
            if (b->text() == QStringLiteral("Apply"))
                apply = b;
        return apply;
    };

    const QStringList boxes = {QStringLiteral("Show splash screen"),
                               QStringLiteral("Enable online signature"),
                               QStringLiteral("Prevent standby mode while running"),
                               QStringLiteral("Start with")};   // "…macOS" / "…Windows" / "…system"
    for (const QString& label : boxes) {
        OptionsDialog dlg(nullptr, nullptr);
        QPushButton* apply = applyOf(dlg);
        QVERIFY(apply);
        QCheckBox* box = nullptr;
        for (QCheckBox* c : dlg.findChildren<QCheckBox*>())
            if (c->text().startsWith(label))
                box = c;
        QVERIFY2(box, qPrintable(label));
        QVERIFY(!apply->isEnabled());
        box->toggle();
        QVERIFY2(apply->isEnabled(), qPrintable(label));
    }

    OptionsDialog dlg(nullptr, nullptr);
    QPushButton* apply = applyOf(dlg);
    QComboBox* lang = nullptr;
    for (QComboBox* c : dlg.findChildren<QComboBox*>())
        if (c->count() > 1 && c->itemText(0) == QStringLiteral("System Default"))
            lang = c;
    QVERIFY(lang);
    QVERIFY(!apply->isEnabled());
    lang->setCurrentIndex(lang->currentIndex() == 0 ? 1 : 0);
    QVERIFY(apply->isEnabled());
}

/// #373: the wizard's "Portable mode" can be changed later
void TestOptionsDialogSizing::generalPageShowsPortableMode()
{
#ifdef Q_OS_MACOS
    QSKIP("macOS keeps the default app itself");
#else
    const bool before = theUiState.portableMode();
    const auto restore = qScopeGuard([before] { theUiState.setPortableMode(before); });
    for (const bool on : {true, false}) {
        theUiState.setPortableMode(on);
        OptionsDialog dlg(nullptr, nullptr);
        auto* box = dlg.findChild<QCheckBox*>(QStringLiteral("optionsPortable"));
        QVERIFY(box);
        QCOMPARE(box->isChecked(), on);
        QPushButton* apply = nullptr;
        for (QPushButton* b : dlg.findChildren<QPushButton*>())
            if (b->text() == QStringLiteral("Apply"))
                apply = b;
        QVERIFY(apply && !apply->isEnabled());
        box->toggle();
        QVERIFY(apply->isEnabled());
        QCOMPARE(theUiState.portableMode(), on);   // not before Apply
    }
#endif
}

// ---------------------------------------------------------------------------
// First start wizard
// ---------------------------------------------------------------------------

namespace {

/// The settings the wizard reads and writes, put back when a test is done.
struct WizardPrefsGuard {
    uint32 capDown = thePrefs.maxGraphDownloadRate();
    uint32 capUp = thePrefs.maxGraphUploadRate();
    uint32 maxDown = thePrefs.maxDownload();
    uint32 maxUp = thePrefs.maxUpload();
    uint16 port = thePrefs.port();
    uint16 udpPort = thePrefs.udpPort();
    bool kad = thePrefs.kadEnabled();
    bool ed2k = thePrefs.networkED2K();
    bool extControls = thePrefs.showExtControls();
    bool usenet = thePrefs.usenetEnabled();
    bool bt = thePrefs.btEnabled();
    bool ed3k = thePrefs.ed3kEnabled();
    Ed3kHosterPrefs hoster = thePrefs.ed3kHoster();
    uint16 maxConnections = thePrefs.maxConnections();

    ~WizardPrefsGuard()
    {
        thePrefs.setMaxConnections(maxConnections);
        thePrefs.setUsenetEnabled(usenet);
        thePrefs.setBtEnabled(bt);
        thePrefs.setEd3kEnabled(ed3k);
        thePrefs.setEd3kHoster(hoster);
        thePrefs.setMaxGraphDownloadRate(capDown);
        thePrefs.setMaxGraphUploadRate(capUp);
        thePrefs.setMaxDownload(maxDown);
        thePrefs.setMaxUpload(maxUp);
        thePrefs.setPort(port);
        thePrefs.setUdpPort(udpPort);
        thePrefs.setKadEnabled(kad);
        thePrefs.setNetworkED2K(ed2k);
        thePrefs.setShowExtControls(extControls);
    }
};

void setBandwidth(uint32 capDown, uint32 capUp, uint32 maxDown, uint32 maxUp)
{
    // capacity first: the upload limit is clamped to it
    thePrefs.setMaxGraphDownloadRate(capDown);
    thePrefs.setMaxGraphUploadRate(capUp);
    thePrefs.setMaxDownload(maxDown);
    thePrefs.setMaxUpload(maxUp);
}

QPushButton* wizardButton(const FirstStartWizard& wizard, const QString& text)
{
    for (QPushButton* b : wizard.findChildren<QPushButton*>())
        if (b->text() == text)
            return b;
    return nullptr;
}

/// Click Next until the last page; returns how many pages that took.
int walkToLastPage(const FirstStartWizard& wizard)
{
    int clicks = 0;
    while (QPushButton* next = wizardButton(wizard, QStringLiteral("Next >"))) {
        if (++clicks > 20)
            break;   // a page refused to let go
        next->click();
    }
    return clicks;
}

QString selectedLine(const FirstStartWizard& wizard)
{
    const auto* list = wizard.findChild<QTreeWidget*>();
    return list && list->currentItem() ? list->currentItem()->text(0) : QString();
}

bool selectLine(const FirstStartWizard& wizard, const QString& name)
{
    auto* list = wizard.findChild<QTreeWidget*>();
    const auto found = list->findItems(name, Qt::MatchExactly);
    if (found.size() != 1)
        return false;
    list->setCurrentItem(found.front());
    return true;
}

} // namespace

/// A fixed-size dialog clips rather than grows, so a wrapped paragraph that does not fit
/// is simply cut — on either page, and the stack is as tall as its taller one.
void TestOptionsDialogSizing::theWizardShowsAllOfItsText()
{
    for (const auto start : {FirstStartWizard::StartPage::Ports, FirstStartWizard::StartPage::Speed}) {
        FirstStartWizard wizard(nullptr, nullptr, start);
        wizard.show();
        QVERIFY(QTest::qWaitForWindowExposed(&wizard));

        for (const QLabel* label : wizard.findChildren<QLabel*>()) {
            if (!label->isVisible() || !label->wordWrap())
                continue;
            QVERIFY2(label->height() >= label->heightForWidth(label->width()),
                     qPrintable(label->text().left(40)));
        }
        const auto* list = wizard.findChild<QTreeWidget*>();
        QCOMPARE(list->isVisible(), start == FirstStartWizard::StartPage::Speed);
    }
}

/// 250/500 were the shipped limits before the speed page existed. An install still on
/// exactly those gets the new defaults by clicking through.
void TestOptionsDialogSizing::theWizardOffersTheNewDefaultsToAnUntunedInstall()
{
    const WizardPrefsGuard guard;
    setBandwidth(500, 250, 500, 250);

    FirstStartWizard wizard(nullptr);
    QCOMPARE(selectedLine(wizard), QStringLiteral("Unknown (recommended defaults)"));

    // Page one: nothing to go back to, and no Finish yet.
    QVERIFY(!wizardButton(wizard, QStringLiteral("< Back"))->isEnabled());
    QVERIFY(!wizardButton(wizard, QStringLiteral("Finish")));
    wizardButton(wizard, QStringLiteral("Next >"))->click();
    QVERIFY(wizardButton(wizard, QStringLiteral("< Back"))->isEnabled());
    QCOMPARE(wizard.result(), int(QDialog::Rejected));   // still open
    walkToLastPage(wizard);

    wizardButton(wizard, QStringLiteral("Finish"))->click();
    QCOMPARE(wizard.result(), int(QDialog::Accepted));

    const QCborMap applied = wizard.appliedSettings();
    QCOMPARE(applied.value(QStringLiteral("maxDownload")).toInteger(-1), 0);   // unlimited
    QCOMPARE(applied.value(QStringLiteral("maxUpload")).toInteger(), 500);
    QCOMPARE(applied.value(QStringLiteral("maxGraphDownloadRate")).toInteger(), 12500);
    QCOMPARE(applied.value(QStringLiteral("maxGraphUploadRate")).toInteger(), 1250);
    QCOMPARE(thePrefs.maxDownload(), 0u);
    QCOMPARE(thePrefs.maxUpload(), 500u);
}

/// The wizard also runs once after an upgrade, on installs that were set up years ago.
/// Clicking through must not move their limits, nor switch a disabled UDP port back on.
void TestOptionsDialogSizing::theWizardLeavesTunedLimitsAndADisabledUdpPortAlone()
{
    const WizardPrefsGuard guard;
    setBandwidth(9000, 900, 8000, 700);
    thePrefs.setPort(4662);
    thePrefs.setUdpPort(0);

    thePrefs.setKadEnabled(true);
    thePrefs.setNetworkED2K(true);

    FirstStartWizard wizard(nullptr);
    QCOMPARE(selectedLine(wizard), QStringLiteral("Keep current settings"));

    // G47: Kad runs over UDP. With UDP off its box is unticked and greyed
    // (MFC PShtWiz1.cpp:662-668); it used to stay ticked.
    QCheckBox* kad = nullptr;
    for (QCheckBox* box : wizard.findChildren<QCheckBox*>())
        if (box->text() == QStringLiteral("Kad"))
            kad = box;
    QVERIFY(kad);
    QVERIFY(!kad->isEnabled());
    QVERIFY(!kad->isChecked());

    walkToLastPage(wizard);
    wizardButton(wizard, QStringLiteral("Finish"))->click();
    QCOMPARE(wizard.result(), int(QDialog::Accepted));

    const QCborMap applied = wizard.appliedSettings();
    QCOMPARE(applied.value(QStringLiteral("kadEnabled")).toBool(true), false);
    QVERIFY(!applied.contains(QStringLiteral("maxDownload")));
    QVERIFY(!applied.contains(QStringLiteral("maxGraphUploadRate")));
    QCOMPARE(applied.value(QStringLiteral("port")).toInteger(), 4662);
    QCOMPARE(applied.value(QStringLiteral("udpPort")).toInteger(-1), 0);
    QCOMPARE(thePrefs.maxDownload(), 8000u);
    QCOMPARE(thePrefs.maxUpload(), 700u);
    QCOMPARE(thePrefs.udpPort(), uint16(0));
}

void TestOptionsDialogSizing::aWizardLineTypeBecomesCapacityAndLimits()
{
    const WizardPrefsGuard guard;
    setBandwidth(9000, 900, 8000, 700);

    // Opened the way Options > Connection > Wizard does: straight on the speed page.
    FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Speed);
    QVERIFY(selectLine(wizard, QStringLiteral("VDSL 100")));
    wizardButton(wizard, QStringLiteral("Finish"))->click();
    QCOMPARE(wizard.result(), int(QDialog::Accepted));

    const QCborMap applied = wizard.appliedSettings();
    QCOMPARE(applied.value(QStringLiteral("maxGraphDownloadRate")).toInteger(), 12207);
    QCOMPARE(applied.value(QStringLiteral("maxGraphUploadRate")).toInteger(), 4883);
    QCOMPARE(applied.value(QStringLiteral("maxDownload")).toInteger(), 10986);
    QCOMPARE(applied.value(QStringLiteral("maxUpload")).toInteger(), 3906);
    // The core clamps the upload limit to the capacity; set in the wrong order it would
    // have been cut to the old 900.
    QCOMPARE(thePrefs.maxUpload(), 3906u);
    QCOMPARE(thePrefs.maxGraphUploadRate(), 4883u);
}

// More connections for a fast upload, so the auto Kad buddy slots are not capped by them
void TestOptionsDialogSizing::aFastUploadRaisesTheConnectionLimit()
{
    const WizardPrefsGuard guard;
    thePrefs.setMaxConnections(500);

    {   // 40 Mbit/s up: left alone
        FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Speed);
        QVERIFY(selectLine(wizard, QStringLiteral("VDSL 100")));
        wizardButton(wizard, QStringLiteral("Finish"))->click();
        QVERIFY(!wizard.appliedSettings().contains(QStringLiteral("maxConnections")));
        QCOMPARE(thePrefs.maxConnections(), uint16(500));
    }
    {   // 500 Mbit/s up
        FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Speed);
        QVERIFY(selectLine(wizard, QStringLiteral("Fiber 1000")));
        wizardButton(wizard, QStringLiteral("Finish"))->click();
        QCOMPARE(wizard.appliedSettings().value(QStringLiteral("maxConnections")).toInteger(),
                 qint64{kFastLineConnections});
        QCOMPARE(thePrefs.maxConnections(), uint16(kFastLineConnections));
        QCOMPARE(thePrefs.servedBuddyLimit(), uint16(64));
    }
    {   // 1 Gbit/s up
        FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Speed);
        QVERIFY(selectLine(wizard, QStringLiteral("Fiber symmetric")));
        wizardButton(wizard, QStringLiteral("Finish"))->click();
        QCOMPARE(thePrefs.maxConnections(), uint16(kGigabitLineConnections));
        QCOMPARE(thePrefs.servedBuddyLimit(), uint16(128));
    }
    {   // a slower line never lowers it again
        FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Speed);
        QVERIFY(selectLine(wizard, QStringLiteral("ADSL2+")));
        wizardButton(wizard, QStringLiteral("Finish"))->click();
        QCOMPARE(thePrefs.maxConnections(), uint16(kGigabitLineConnections));
    }
}

void TestOptionsDialogSizing::theWizardRateFieldsFollowTheLineAndSwitchToCustom()
{
    const WizardPrefsGuard guard;
    FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Speed);

    const auto spins = wizard.findChildren<QDoubleSpinBox*>();
    QCOMPARE(spins.size(), 2);
    QVERIFY(selectLine(wizard, QStringLiteral("Starlink 200")));
    // Never greyed out: they show the line and take an edit at once.
    QVERIFY(spins[0]->isEnabled() && spins[1]->isEnabled());
    QCOMPARE(spins[0]->value(), 200.0);
    QCOMPARE(spins[1]->value(), 20.0);
    QCOMPARE(selectedLine(wizard), QStringLiteral("Starlink 200"));

    spins[1]->setValue(25.0);
    QCOMPARE(selectedLine(wizard), QStringLiteral("Custom"));
    QCOMPARE(spins[0]->value(), 200.0);   // the other rate carries over

    wizardButton(wizard, QStringLiteral("Finish"))->click();
    const QCborMap applied = wizard.appliedSettings();
    QCOMPARE(applied.value(QStringLiteral("maxGraphDownloadRate")).toInteger(), 24414);
    QCOMPARE(applied.value(QStringLiteral("maxGraphUploadRate")).toInteger(), 3052);
}

void TestOptionsDialogSizing::theWizardLimitFieldsFollowTheLineAndTakeAnEdit()
{
    const WizardPrefsGuard guard;
    setBandwidth(9000, 900, 8000, 700);
    FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Speed);

    auto* down = wizard.findChild<QSpinBox*>(QStringLiteral("limitDown"));
    auto* up = wizard.findChild<QSpinBox*>(QStringLiteral("limitUp"));
    QVERIFY(down && up);
    QCOMPARE(selectedLine(wizard), QStringLiteral("Keep current settings"));
    QCOMPARE(down->value(), 8000);
    QCOMPARE(up->value(), 700);

    QVERIFY(selectLine(wizard, QStringLiteral("VDSL 100")));
    QCOMPARE(down->value(), 10986);
    QCOMPARE(up->value(), 3906);

    // A typed limit keeps the line, and 0 is unlimited.
    down->setValue(0);
    up->setValue(2000);
    QCOMPARE(selectedLine(wizard), QStringLiteral("VDSL 100"));
    QCOMPARE(down->text(), QStringLiteral("Unlimited"));

    wizardButton(wizard, QStringLiteral("Finish"))->click();
    const QCborMap applied = wizard.appliedSettings();
    QCOMPARE(applied.value(QStringLiteral("maxGraphDownloadRate")).toInteger(), 12207);
    QCOMPARE(applied.value(QStringLiteral("maxGraphUploadRate")).toInteger(), 4883);
    QCOMPARE(applied.value(QStringLiteral("maxDownload")).toInteger(), 0);
    QCOMPARE(applied.value(QStringLiteral("maxUpload")).toInteger(), 2000);

    // On "Keep current settings" a typed limit is written; above the capacity raises it.
    FirstStartWizard keep(nullptr, nullptr, FirstStartWizard::StartPage::Speed);
    QCOMPARE(selectedLine(keep), QStringLiteral("Keep current settings"));
    keep.findChild<QSpinBox*>(QStringLiteral("limitUp"))->setValue(6000);
    wizardButton(keep, QStringLiteral("Finish"))->click();
    QCOMPARE(keep.appliedSettings().value(QStringLiteral("maxUpload")).toInteger(), 6000);
    QCOMPARE(keep.appliedSettings().value(QStringLiteral("maxGraphUploadRate")).toInteger(), 6000);
    QCOMPARE(thePrefs.maxUpload(), 6000u);
}

/// G32, deliberate: two settings pages. MFC's seven (PShtWiz1.cpp:775-797) were tried and
/// taken back — nick, autoconnect, priorities and obfuscation stay in Options.
/// Before them the legacy import page, left out when nothing is found (no core here).
void TestOptionsDialogSizing::theWizardHasTwoSettingsPages()
{
    const WizardPrefsGuard guard;
    thePrefs.setKadEnabled(true);
    thePrefs.setNetworkED2K(true);
    thePrefs.setUdpPort(4672);

    FirstStartWizard wizard(nullptr);
    auto* pages = wizard.findChild<QStackedWidget*>();
    QVERIFY(pages);
    QCOMPARE(pages->count(), 3);   // import, ports, speed
    QCOMPARE(pages->currentIndex(), 0);
    QTRY_COMPARE(pages->currentIndex(), 1);   // queued "nothing to import" skips it
    const QPushButton* back = wizardButton(wizard, QStringLiteral("< Back"));
    QVERIFY(back && !back->isEnabled());   // no way back to the skipped page
    QCOMPARE(walkToLastPage(wizard), 1);
    QVERIFY(wizardButton(wizard, QStringLiteral("Finish")));

    // Finish writes nothing the two pages do not show
    wizardButton(wizard, QStringLiteral("Finish"))->click();
    const QCborMap applied = wizard.appliedSettings();
    for (const char* key : {"nick", "autoConnect", "autoDownloadPriority", "autoSharedFilesPriority",
                            "safeServerConnect", "cryptLayerRequested", "startWithOS"})
        QVERIFY2(!applied.contains(QString::fromLatin1(key)), key);

    FirstStartWizard speed(nullptr, nullptr, FirstStartWizard::StartPage::Speed);
    QCOMPARE(speed.findChild<QStackedWidget*>()->currentIndex(), 2);
}

/// The Display page's "Show more controls" switch, offered on the first page too.
void TestOptionsDialogSizing::theWizardSetsAdvancedControls()
{
    const WizardPrefsGuard guard;
    thePrefs.setKadEnabled(true);
    thePrefs.setNetworkED2K(true);
    thePrefs.setShowExtControls(true);

    FirstStartWizard wizard(nullptr);
    auto* ext = wizard.findChild<QCheckBox*>(QStringLiteral("wizardExtControls"));
    QVERIFY(ext);
    QVERIFY(ext->isChecked());
    QVERIFY(ext->isVisibleTo(wizard.findChild<QStackedWidget*>()->widget(1)));   // ports page

    ext->setChecked(false);
    walkToLastPage(wizard);
    wizardButton(wizard, QStringLiteral("Finish"))->click();
    QCOMPARE(wizard.appliedSettings().value(QStringLiteral("showExtControls")).toBool(true), false);
    QVERIFY(!thePrefs.showExtControls());
}

/// #103: Usenet, BitTorrent, ed3k and hosters are picked on the first page too.
void TestOptionsDialogSizing::theWizardSwitchesEveryNetwork()
{
    const WizardPrefsGuard guard;
    thePrefs.setKadEnabled(true);
    thePrefs.setNetworkED2K(true);
    thePrefs.setUsenetEnabled(false);
    thePrefs.setBtEnabled(true);
    thePrefs.setEd3kEnabled(true);
    Ed3kHosterPrefs h = thePrefs.ed3kHoster();
    h.enabled = true;
    thePrefs.setEd3kHoster(h);

    FirstStartWizard wizard(nullptr);
    auto* usenet = wizard.findChild<QCheckBox*>(QStringLiteral("wizardUsenet"));
    auto* bt = wizard.findChild<QCheckBox*>(QStringLiteral("wizardBt"));
    auto* ed3k = wizard.findChild<QCheckBox*>(QStringLiteral("wizardEd3k"));
    auto* hoster = wizard.findChild<QCheckBox*>(QStringLiteral("wizardHoster"));
    QVERIFY(usenet && bt && ed3k && hoster);
    QVERIFY(!usenet->isChecked() && bt->isChecked() && ed3k->isChecked() && hoster->isChecked());
    QVERIFY(hoster->isEnabled());

    // hosters run on ed3k: greyed with it
    ed3k->setChecked(false);
    QVERIFY(!hoster->isEnabled());
    hoster->setChecked(false);
    bt->setChecked(false);
    usenet->setChecked(true);

    walkToLastPage(wizard);
    wizardButton(wizard, QStringLiteral("Finish"))->click();
    const QCborMap applied = wizard.appliedSettings();
    QCOMPARE(applied.value(QStringLiteral("usenetEnabled")).toBool(false), true);
    QCOMPARE(applied.value(QStringLiteral("btEnabled")).toBool(true), false);
    QCOMPARE(applied.value(QStringLiteral("ed3kEnabled")).toBool(true), false);
    QCOMPARE(applied.value(QStringLiteral("ed3kHosterEnabled")).toBool(true), false);
    QVERIFY(thePrefs.usenetEnabled() && !thePrefs.btEnabled() && !thePrefs.ed3kEnabled());
    QVERIFY(!thePrefs.ed3kHoster().enabled);
}

/// G47, the other direction: with UDP on, Kad is free and follows its setting. UDP off is
/// config-file only (udpPort: 0), so the wizard has no switch for it.
void TestOptionsDialogSizing::theWizardTicksKadWhileUdpIsOn()
{
    const WizardPrefsGuard guard;
    thePrefs.setUdpPort(4672);

    QCheckBox* kad = nullptr;
    const auto findKad = [&kad](const FirstStartWizard& wizard) {
        kad = nullptr;
        for (QCheckBox* b : wizard.findChildren<QCheckBox*>()) {
            QVERIFY2(b->text() != QStringLiteral("Disable"), "UDP off has no GUI switch");
            if (b->text() == QStringLiteral("Kad"))
                kad = b;
        }
    };

    thePrefs.setKadEnabled(true);
    FirstStartWizard on(nullptr);
    findKad(on);
    QVERIFY(kad);
    QVERIFY(kad->isEnabled() && kad->isChecked());
    QVERIFY(kad->toolTip().isEmpty());

    thePrefs.setKadEnabled(false);
    FirstStartWizard off(nullptr);
    findKad(off);
    QVERIFY(kad);
    QVERIFY(kad->isEnabled() && !kad->isChecked());
}

void TestOptionsDialogSizing::theWizardNeedsANetwork()
{
    const WizardPrefsGuard guard;
    thePrefs.setKadEnabled(false);
    thePrefs.setNetworkED2K(false);
    thePrefs.setUsenetEnabled(false);
    thePrefs.setBtEnabled(false);
    thePrefs.setEd3kEnabled(false);

    FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Speed);

    // The refusal is a modal box; answer it or the click never returns.
    bool warned = false;
    QTimer::singleShot(0, &wizard, [&warned] {
        if (QWidget* box = QApplication::activeModalWidget()) {
            warned = true;
            box->close();
        }
    });
    wizardButton(wizard, QStringLiteral("Finish"))->click();

    QVERIFY(warned);
    QCOMPARE(wizard.result(), int(QDialog::Rejected));
    QVERIFY(wizard.appliedSettings().isEmpty());
    // ...and it is back on the page where that can be fixed.
    QVERIFY(wizardButton(wizard, QStringLiteral("Next >")));
}

void TestOptionsDialogSizing::theWizardReportsTheRealPortMappingResult()
{
    const WizardPrefsGuard guard;
    FirstStartWizard wizard(nullptr, nullptr, FirstStartWizard::StartPage::Ports);   // where the status is shown
    wizard.show();
    QVERIFY(QTest::qWaitForWindowExposed(&wizard));
    auto* status = wizard.findChild<QLabel*>(QStringLiteral("upnpStatus"));
    auto* progress = wizard.findChild<QProgressBar*>();
    QVERIFY(status && progress);
    const QSize before = wizard.size();

    const auto info = [](PortMapStatus s, const QString& method = {}, const QString& address = {}) {
        QCborMap map;
        map.insert(QStringLiteral("status"), static_cast<int>(s));
        map.insert(QStringLiteral("methodText"), method);
        map.insert(QStringLiteral("externalAddress"), address);
        return map;
    };

    // Still probing: no verdict yet.
    wizard.showPortMapStatus(info(PortMapStatus::Probing));
    QCOMPARE(portMapStatusSummary(info(PortMapStatus::Probing)).outcome, PortMapOutcome::Pending);
    QVERIFY(!status->text().isEmpty());

    wizard.showPortMapStatus(info(PortMapStatus::Mapped, QStringLiteral("PCP"), QStringLiteral("203.0.113.7")));
    QVERIFY(status->text().contains(QStringLiteral("PCP")));
    QVERIFY(status->text().contains(QStringLiteral("203.0.113.7")));
    QVERIFY(!progress->isVisible());
    QCOMPARE(portMapStatusSummary(info(PortMapStatus::Mapped)).outcome, PortMapOutcome::Ok);

    // Granted behind carrier-grade NAT is not a success; the longest text must fit.
    wizard.showPortMapStatus(info(PortMapStatus::Degraded, QStringLiteral("UPnP"), QStringLiteral("100.83.250.167")));
    QCOMPARE(portMapStatusSummary(info(PortMapStatus::Degraded)).outcome, PortMapOutcome::Warning);
    QVERIFY(status->text().contains(QStringLiteral("100.83.250.167")));
    QCoreApplication::processEvents();
    QVERIFY2(status->height() >= status->heightForWidth(status->width()),
             qPrintable(QStringLiteral("status label is %1 px high, text needs %2")
                            .arg(status->height()).arg(status->heightForWidth(status->width()))));
    QCOMPARE(wizard.size(), before);

    for (const PortMapStatus failed : {PortMapStatus::NotMapped, PortMapStatus::Failed, PortMapStatus::Disabled})
        QCOMPARE(portMapStatusSummary(info(failed)).outcome, PortMapOutcome::Failed);
}

void TestOptionsDialogSizing::theWizardDoesNotWaitWithoutACore()
{
    const WizardPrefsGuard guard;
    FirstStartWizard wizard(nullptr);
    wizard.show();
    QVERIFY(QTest::qWaitForWindowExposed(&wizard));

    wizardButton(wizard, QStringLiteral("Use UPnP to Setup Ports"))->click();

    QVERIFY(!wizard.findChild<QProgressBar*>()->isVisible());
    QVERIFY(wizardButton(wizard, QStringLiteral("Use UPnP to Setup Ports"))->isEnabled());
    QVERIFY(!wizard.findChild<QLabel*>(QStringLiteral("upnpStatus"))->text().isEmpty());
}

/// A live rebind is a status bar line; anything that leaves the old ports up needs a box
/// naming the ports still in use.
void TestOptionsDialogSizing::aPortChangeIsReportedAsItWasApplied()
{
    const auto reply = [](PortApplyResult result) {
        return QCborMap{{QStringLiteral("ports"), int(result)},
                        {QStringLiteral("tcpPort"), 5662},
                        {QStringLiteral("udpPort"), 5672}};
    };

    QVERIFY(portChangeSummary(reply(PortApplyResult::Unchanged)).text.isEmpty());
    QVERIFY(portChangeSummary(QCborMap{}).text.isEmpty());   // older core: no field

    const PortChangeSummary applied = portChangeSummary(reply(PortApplyResult::Applied));
    QVERIFY(!applied.needsAttention);
    QVERIFY(applied.text.contains(QStringLiteral("5662")));
    QVERIFY(applied.text.contains(QStringLiteral("5672")));

    for (const PortApplyResult kept : {PortApplyResult::RestartRequired, PortApplyResult::BindFailed}) {
        const PortChangeSummary summary = portChangeSummary(reply(kept));
        QVERIFY(summary.needsAttention);
        QVERIFY(summary.text.contains(QStringLiteral("5662")));
        QVERIFY(summary.text.contains(QStringLiteral("5672")));
    }
    QVERIFY(portChangeSummary(reply(PortApplyResult::RestartRequired))
                .text.contains(QStringLiteral("restarting")));
}

/// The button restarts the core, so it belongs on the one notice a restart resolves.
void TestOptionsDialogSizing::onlyAPendingPortChangeOffersARestart()
{
    const auto show = [](PortApplyResult result, std::function<void()> restart) {
        const QCborMap map{{QStringLiteral("ports"), int(result)},
                           {QStringLiteral("tcpPort"), 5662},
                           {QStringLiteral("udpPort"), 5672}};
        QWidget owner;
        showPortChangeResult(&owner, Ipc::IpcMessage::makeResult(1, true, QCborValue(map)),
                             std::move(restart));
        auto* box = owner.findChild<QMessageBox*>();
        int buttons = -1;
        if (box) {
            buttons = int(box->buttons().size());
            box->buttons().constFirst()->click();
        }
        return buttons;
    };

    int restarts = 0;
    QCOMPARE(show(PortApplyResult::RestartRequired, [&restarts] { ++restarts; }), 2);
    QCOMPARE(restarts, 1);   // first button is Restart Now

    QCOMPARE(show(PortApplyResult::BindFailed, [&restarts] { ++restarts; }), 1);
    QCOMPARE(show(PortApplyResult::RestartRequired, {}), 1);   // nothing to restart with
    QCOMPARE(restarts, 1);
}

// A tab bar without scroll buttons (macOS) elides its titles when squeezed; the default
// width has to leave them readable, while the minimum stays the designed one.
void TestOptionsDialogSizing::defaultWidthShowsEveryTabTitle()
{
    const auto build = [](QDialog& dialog, bool scrollButtons) {
        auto* layout = new QVBoxLayout(&dialog);
        auto* tabs = new QTabWidget;
        tabs->setUsesScrollButtons(scrollButtons);
        tabs->setElideMode(Qt::ElideRight);   // macOS style default; Windows' ElideNone can't squeeze
        for (int i = 0; i < 8; ++i)
            tabs->addTab(new QWidget, QStringLiteral("A rather long tab title %1").arg(i));
        layout->addWidget(tabs);
        eMule::DialogSizing::applySize(&dialog, QSize(300, 200), QSize(320, 240));
        return tabs;
    };

    QDialog squeezing;
    const QTabWidget* tabs = build(squeezing, false);
    const int titles = tabs->tabBar()->sizeHint().width();
    QVERIFY(titles > 320);
    if (titles + 80 > squeezing.screen()->availableGeometry().width())
        QSKIP("screen too narrow for the tab row");
    QVERIFY2(squeezing.width() >= titles, qPrintable(QStringLiteral("%1 < %2")
                                              .arg(squeezing.width()).arg(titles)));
    QVERIFY(squeezing.minimumWidth() < titles);
    QCOMPARE(squeezing.height(), 240);
    squeezing.show();
    QVERIFY(QTest::qWaitForWindowExposed(&squeezing));
    QVERIFY2(tabs->tabBar()->width() >= titles, qPrintable(QStringLiteral("%1 < %2")
                                                    .arg(tabs->tabBar()->width()).arg(titles)));

    // One more tab while the window is up (a walker step onto an archive): it follows
    auto* live = squeezing.findChild<QTabWidget*>();
    live->addTab(new QWidget, QStringLiteral("One more long tab title"));
    const int wider = live->tabBar()->sizeHint().width();
    QVERIFY(wider > titles);
    if (wider + 80 <= squeezing.screen()->availableGeometry().width()) {
        eMule::DialogSizing::applySize(&squeezing, QSize(300, 200), QSize(320, 240));
        QVERIFY2(squeezing.width() >= wider, qPrintable(QStringLiteral("%1 < %2")
                                                 .arg(squeezing.width()).arg(wider)));

        // ...but a narrower size the user picks afterwards survives the next re-fit
        const int chosen = squeezing.minimumWidth() + 10;   // the squeezed tabs set the floor
        QVERIFY(chosen < wider);
        squeezing.resize(chosen, squeezing.height());
        eMule::DialogSizing::applySize(&squeezing, QSize(300, 200), QSize(320, 240));
        QCOMPARE(squeezing.width(), chosen);
    }

    QDialog scrolling;   // arrows keep the titles whole; nothing to widen
    build(scrolling, true);
    QCOMPARE(scrolling.width(), 320);
}

/// Issue #10, the Windows half. QWindowsWindow corrects every resize of a top-level
/// whose widget hasHeightForWidth() to QLayout::closestAcceptableSize() -- i.e. up to the
/// layout's minimumHeightForWidth(), which behind the scroll areas is the tallest page's
/// full content (~1000 px). The explicit minimum does not stop it, and no other platform
/// does it, so the check asks what QWidgetWindow asks before correcting.
void TestOptionsDialogSizing::windowsDoesNotForceTheContentHeight()
{
    theUiState.setDialogSize(kSizeKey, {});
    OptionsDialog dlg(nullptr, nullptr);

    const QWidget* window = &dlg;   // through the base: that is how Qt calls it
    QVERIFY2(!window->hasHeightForWidth(),
             "a height-for-width window is resized by Windows to the content's full height");
}

/// The tree was rooted at the home folder, so a folder on another drive (E:, an external
/// volume) could not be shared from this page at all.
void TestOptionsDialogSizing::theSharedDirTreeStartsAtTheMachineRoot()
{
    // Before the dialog: the model lists a folder once, when it is first asked for
    QTemporaryDir scratch(QDir::homePath() + QStringLiteral("/emuleqt-dirtree-XXXXXX"));
    QVERIFY(scratch.isValid());
    QVERIFY(QDir(scratch.path()).mkdir(QStringLiteral("shown")));
    QVERIFY(QDir(scratch.path()).mkdir(QStringLiteral(".hidden")));
#ifdef Q_OS_WIN
    // no dot convention here: hidden is the file attribute
    const QString hidden = QDir::toNativeSeparators(QDir(scratch.path()).filePath(QStringLiteral(".hidden")));
    QVERIFY(SetFileAttributesW(reinterpret_cast<LPCWSTR>(hidden.utf16()), FILE_ATTRIBUTE_HIDDEN));
#endif

    OptionsDialog dlg(nullptr, nullptr);
    auto* tree = stackOf(dlg)->widget(OptionsDialog::PageDirectories)->findChild<QTreeView*>();
    QVERIFY(tree);
    // read on a worker (a sleeping disk froze the dialog); Windows adds UNC roots to it
    auto* folders = qobject_cast<FolderTreeModel*>(tree->model());
    QVERIFY(folders);
    QVERIFY(!tree->rootIndex().isValid());

    // Home is still where the tree opens, now below a drive root.
    // Asked again: the dialog's own reveal may be over before a spy could see it
    QTRY_VERIFY(!folders->homePath().isEmpty());
    QCOMPARE(SharedDirState::dirKey(folders->homePath()), SharedDirState::dirKey(QDir::homePath()));
    const QPersistentModelIndex home = revealFolder(*folders, folders->homePath());
    QVERIFY(home.isValid());
    QTRY_VERIFY(tree->isExpanded(home));   // the dialog expands what is revealed
    QModelIndex top = home;
    while (top.parent().isValid())
        top = top.parent();
    QVERIFY(QDir(folders->filePath(top)).isRoot());

    // Hidden folders (dot or, on Windows, the attribute) are not listed
    const QPersistentModelIndex dir = revealFolder(*folders, scratch.path());
    QVERIFY(dir.isValid());
    folders->fetchMore(dir);
    QTRY_COMPARE(folders->rowCount(dir), 1);
    QCOMPARE(folders->index(0, 0, dir).data().toString(), QStringLiteral("shown"));

#ifdef Q_OS_MACOS
    // every other disk is a root of its own, like a drive; the boot volume's alias
    // in /Volumes would only list "/" again
    for (int row = 0; row < folders->rowCount(); ++row) {
        const QModelIndex idx = folders->index(row, 0);
        const QString path = folders->filePath(idx);
        if (path == QLatin1String("/"))
            continue;
        if (path.isEmpty()) {
            // a NAS like Finder's Locations: no folder, no check box; its shares below
            QVERIFY(!(folders->flags(idx) & Qt::ItemIsUserCheckable));
            QVERIFY(folders->rowCount(idx) > 0);
            for (int s = 0; s < folders->rowCount(idx); ++s)
                QVERIFY(QDir::isAbsolutePath(folders->filePath(folders->index(s, 0, idx))));
            continue;
        }
        if (!path.startsWith(QLatin1String("/Volumes/")))
            continue;   // FUSE mounts elsewhere (Mountain Duck) stay roots too
        QVERIFY2(path.startsWith(QLatin1String("/Volumes/")), qPrintable(path));
        QVERIFY2(!QFileInfo(path).isSymLink(), qPrintable(path));
    }
#endif
}

/// Report #9: Ctrl+click (MFC OnLButtonDown, DirectoryTreeCtrl.cpp:136) checked only the
/// one folder. It takes every folder below with it, both ways.
void TestOptionsDialogSizing::ctrlClickSharesTheSubdirectories()
{
    QTemporaryDir scratch(QDir::homePath() + QStringLiteral("/emuleqt-dirtree-XXXXXX"));
    QVERIFY(scratch.isValid());
    const QString root = QDir::cleanPath(scratch.path());
    QVERIFY(QDir(root).mkpath(QStringLiteral("a/a1")));
    QVERIFY(QDir(root).mkpath(QStringLiteral("b")));

    OptionsDialog dlg(nullptr, nullptr);
    dlg.selectPage(OptionsDialog::PageDirectories);
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    auto* tree = stackOf(dlg)->widget(OptionsDialog::PageDirectories)->findChild<QTreeView*>();
    QVERIFY(tree);
    auto* folders = qobject_cast<FolderTreeModel*>(tree->model());
    QVERIFY(folders);
    QTRY_VERIFY(!folders->homePath().isEmpty());   // the dialog's home reveal would replace ours
    const QPersistentModelIndex dir = revealFolder(*folders, root);
    // checks below dir live as paths: its subfolders need not be loaded
    const auto checkOf = [&](const QString& rel) {
        const QString key = SharedDirState::dirKey(rel.isEmpty() ? root : root + u'/' + rel);
        return std::ranges::any_of(folders->checkedPaths(),
                                   [&key](const QString& p) { return SharedDirState::dirKey(p) == key; })
                   ? int(Qt::Checked) : int(Qt::Unchecked);
    };
    QVERIFY(dir.isValid());
    tree->scrollTo(dir);
    QTRY_VERIFY(tree->visualRect(dir).isValid());
    const auto clickBox = [&](Qt::KeyboardModifiers mods) {
        QStyleOptionViewItem opt;
        opt.initFrom(tree);
        opt.rect = tree->visualRect(dir);
        opt.features |= QStyleOptionViewItem::HasCheckIndicator;
        const QRect box = tree->style()->subElementRect(
            QStyle::SE_ItemViewItemCheckIndicator, &opt, tree);
        QTest::mouseClick(tree->viewport(), Qt::LeftButton, mods, box.center());
    };

    // the subtree may follow later: FolderTreeModel walks it off-thread
    clickBox(Qt::ControlModifier);
    QTRY_COMPARE(checkOf(QString()), int(Qt::Checked));
    QTRY_COMPARE(checkOf(QStringLiteral("a")), int(Qt::Checked));
    QTRY_COMPARE(checkOf(QStringLiteral("a/a1")), int(Qt::Checked));
    QTRY_COMPARE(checkOf(QStringLiteral("b")), int(Qt::Checked));

    clickBox(Qt::ControlModifier);
    QTRY_COMPARE(checkOf(QString()), int(Qt::Unchecked));
    QTRY_COMPARE(checkOf(QStringLiteral("a/a1")), int(Qt::Unchecked));

    // A plain click still toggles the one folder
    clickBox(Qt::NoModifier);
    QTRY_COMPARE(checkOf(QString()), int(Qt::Checked));
    QCOMPARE(checkOf(QStringLiteral("a")), int(Qt::Unchecked));
}

/// The folder tree's right click menu (MFC CDirectoryTreeCtrl::OnContextMenu); on macOS
/// also what Ctrl+click opens. A folder's own check leaves those below alone.
void TestOptionsDialogSizing::directoriesPageShowsFolderStatus()
{
    QTemporaryDir dir;
    OptionsDialog dlg(nullptr, nullptr);
    dlg.selectPage(OptionsDialog::PageDirectories);
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    QWidget* page = stackOf(dlg)->widget(OptionsDialog::PageDirectories);
    auto* edit = page->findChild<QLineEdit*>();   // Incoming comes first
    auto* label = page->findChild<QLabel*>(QStringLiteral("folderStatus"));
    QVERIFY(edit && label);
    edit->setText(dir.path());
    QTRY_VERIFY2(label->text().contains(QStringLiteral("free")), qPrintable(label->text()));
    edit->setText(dir.filePath(QStringLiteral("gone")));
    QVERIFY(label->text().isEmpty());   // never the old folder's state
    QTRY_COMPARE(label->text(), OptionsDialog::tr("The folder does not exist"));

    // a shared folder that is gone has no row in the tree: named below it
    auto* folders = qobject_cast<FolderTreeModel*>(page->findChild<QTreeView*>()->model());
    QVERIFY(folders);
    folders->setCheckedPaths({dir.path(), dir.filePath(QStringLiteral("lost share"))});
    emit folders->checksChanged();
    const auto named = [page] {
        for (const QLabel* l : page->findChildren<QLabel*>())
            if (l->isVisible() && l->text().contains(QStringLiteral("lost share")))
                return true;
        return false;
    };
    QTRY_VERIFY(named());
}

void TestOptionsDialogSizing::shareWarningNamesAndCounts()
{
    ShareScan scan;
    scan.files = 42;
    scan.sensitive = 25;
    for (int i = 0; i < 25; ++i)
        scan.listed << QStringLiteral("/s/key%1.pem").arg(i);
    const QString text = ShareCheck::warningText(scan);
    QVERIFY(text.contains(QStringLiteral("42")));
    QVERIFY(text.contains(QStringLiteral("key19.pem")) && !text.contains(QStringLiteral("key20.pem")));

    // nothing suspicious: no question, straight on
    QTemporaryDir dir;
    QFile f(dir.filePath(QStringLiteral("movie.mkv")));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.close();
    QWidget parent;
    std::optional<bool> go;
    ShareCheck::confirm(nullptr, &parent, {dir.path()}, [&go](bool g) { go = g; });
    QTRY_VERIFY(go.has_value());
    QVERIFY(*go);

    // a key: asked, No is the default
    QVERIFY(QFile::copy(f.fileName(), dir.filePath(QStringLiteral("server.pem"))));
    go.reset();
    QString asked;
    QTimer closer;
    connect(&closer, &QTimer::timeout, this, [&asked] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            asked = box->text();
            box->defaultButton()->click();
        }
    });
    closer.start(20);
    ShareCheck::confirm(nullptr, &parent, {dir.path()}, [&go](bool g) { go = g; });
    QTRY_VERIFY(go.has_value());
    QVERIFY(!*go);
    QVERIFY(asked.contains(QStringLiteral("server.pem")) && asked.contains(QStringLiteral("2")));
}

void TestOptionsDialogSizing::sharedDirsMenuSharesTheSubdirectories()
{
    QTemporaryDir scratch(QDir::homePath() + QStringLiteral("/emuleqt-dirtree-XXXXXX"));
    QVERIFY(scratch.isValid());
    const QString root = QDir::cleanPath(scratch.path());
    QVERIFY(QDir(root).mkpath(QStringLiteral("a/a1")));
    QVERIFY(QDir(root).mkpath(QStringLiteral("b")));

    OptionsDialog dlg(nullptr, nullptr);
    dlg.selectPage(OptionsDialog::PageDirectories);
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    auto* tree = stackOf(dlg)->widget(OptionsDialog::PageDirectories)->findChild<QTreeView*>();
    QVERIFY(tree);
    auto* folders = qobject_cast<FolderTreeModel*>(tree->model());
    QVERIFY(folders);
    QTRY_VERIFY(!folders->homePath().isEmpty());
    folders->setCheckedPaths({});
    const QPersistentModelIndex dir = revealFolder(*folders, root);
    QVERIFY(dir.isValid());
    tree->scrollTo(dir);
    QTRY_VERIFY(tree->visualRect(dir).isValid());

    const auto checked = [&] {
        QStringList rel;
        for (const QString& p : folders->checkedPaths())
            rel << QDir(root).relativeFilePath(p);
        rel.sort();
        return rel;
    };
    // opens the menu, notes what is enabled, picks @p name ("" = closes it)
    QStringList enabled;
    const auto pick = [&](const QString& name) {
        enabled.clear();
        QTimer::singleShot(0, &dlg, [&, name] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (!menu)
                return;
            QAction* hit = nullptr;
            for (QAction* a : menu->actions()) {
                if (a->isEnabled() && !a->isSeparator())
                    enabled << a->text();
                if (a->text() == name)
                    hit = a;
            }
            menu->close();
            if (hit && hit->isEnabled())
                hit->trigger();
        });
        emit tree->customContextMenuRequested(tree->visualRect(dir).center());
    };
    const QString share = OptionsDialog::tr("Share Directory");
    const QString shareSub = OptionsDialog::tr("Share with Subdirectories");
    const QString unshare = OptionsDialog::tr("Unshare Directory");
    const QString unshareSub = OptionsDialog::tr("Unshare with Subdirectories");

    folders->setCheckedPaths({root + QStringLiteral("/b")});
    pick(share);
    QVERIFY(enabled.contains(share) && enabled.contains(shareSub));
    QVERIFY(!enabled.contains(unshare) && enabled.contains(unshareSub));
    QCOMPARE(checked(), (QStringList{QStringLiteral("."), QStringLiteral("b")}));   // b stays

    // shared already: the subfolders can still follow
    pick(shareSub);
    QVERIFY(!enabled.contains(share) && enabled.contains(unshare));
    QVERIFY(folders->walking());
    QTRY_VERIFY(!folders->walking());
    QCOMPARE(checked(), (QStringList{QStringLiteral("."), QStringLiteral("a"), QStringLiteral("a/a1"),
                                     QStringLiteral("b")}));
    // the core is told to share later subfolders too, counted from the list as loaded
    SharedDirsEdit edit = folders->sharedDirsEdit();
    QCOMPARE(edit.recursive, QStringList{root});
    QCOMPARE(edit.base.value_or(QStringList{}), QStringList{root + QStringLiteral("/b")});
    QVERIFY(edit.unshared.isEmpty());
    // one unchecked before Apply is named: the loaded list never had it
    const QPersistentModelIndex sub = revealFolder(*folders, root + QStringLiteral("/a"));
    QVERIFY(folders->setData(sub, Qt::Unchecked, Qt::CheckStateRole));
    QCOMPARE(folders->sharedDirsEdit().unshared, QStringList{root + QStringLiteral("/a")});
    QVERIFY(folders->setData(sub, Qt::Checked, Qt::CheckStateRole));
    QVERIFY(folders->sharedDirsEdit().unshared.isEmpty());

    pick(unshare);
    QCOMPARE(checked().size(), 3);
    QVERIFY(folders->sharedDirsEdit().recursive.isEmpty());
    pick(unshareSub);
    QVERIFY(folders->checkedPaths().isEmpty());
    folders->sharedDirsSent();
    edit = folders->sharedDirsEdit();
    QVERIFY(edit.unshared.isEmpty() && edit.base && edit.base->isEmpty());

    // unchecked while the disk is still read: the answer does not bring it back
    folders->setSubtreeChecked(dir, true, {root + QStringLiteral("/a")});
    folders->setSubtreeChecked(dir, false);
    QTRY_VERIFY(!folders->walking());
    QVERIFY(folders->checkedPaths().isEmpty());

    // a refused folder is left out, what is below it is not
    folders->setSubtreeChecked(dir, true, {root + QStringLiteral("/a")});
    QTRY_VERIFY(!folders->walking());
    QCOMPARE(checked(), (QStringList{QStringLiteral("."), QStringLiteral("a/a1"), QStringLiteral("b")}));
}

/// Issue #193: typing hides pages without a match, highlights the control and opens
/// its page (the SFV box sits on Usenet > Extended).
void TestOptionsDialogSizing::searchFiltersPagesAndHighlights()
{
    OptionsDialog dlg(nullptr, nullptr);
    auto* search = dlg.findChild<OptionsSearch*>();
    auto* sidebar = dlg.findChild<AccordionSidebar*>();
    QVERIFY(search && sidebar);

    search->search(QStringLiteral("verify SFV"));
    QCOMPARE(search->matchingPages(), QList<int>{OptionsDialog::PageUsenetExtended});
    QCOMPARE(sidebar->currentItemId(), int(OptionsDialog::PageUsenetExtended));
    QVERIFY(!sidebar->isItemHidden(OptionsDialog::PageUsenetExtended));
    QVERIFY(sidebar->isItemHidden(OptionsDialog::PageGeneral));

    const QList<QWidget*> hits = search->highlightedWidgets(OptionsDialog::PageUsenetExtended);
    QCOMPARE(hits.size(), 1);
    auto* box = qobject_cast<QCheckBox*>(hits.first());
    QVERIFY(box);
    QVERIFY(box->text().contains(QStringLiteral("SFV")));
    QVERIFY(stackOf(dlg)->widget(OptionsDialog::PageUsenetExtended)->isAncestorOf(box));

    // cleared: every page back, the page stays
    search->search(QString());
    QVERIFY(search->matchingPages().isEmpty());
    for (int id : sidebar->itemIds())
        QVERIFY2(!sidebar->isItemHidden(id), pageName(id));
    QCOMPARE(sidebar->currentItemId(), int(OptionsDialog::PageUsenetExtended));
}

/// Rows of a settings tree are searched; rows of data tables are not.
void TestOptionsDialogSizing::searchFindsSettingsTreeRows()
{
    OptionsDialog dlg(nullptr, nullptr);
    auto* search = dlg.findChild<OptionsSearch*>();
    search->search(QStringLiteral("server channel list"));
    QVERIFY(search->matchingPages().contains(OptionsDialog::PageIRC));
    const auto items = search->highlightedItems(OptionsDialog::PageIRC);
    QCOMPARE(items.size(), 1);
    QVERIFY(items.first()->text(0).contains(QStringLiteral("channel list")));

    // the highlight layer stays over the page shown (QStackedLayout raises each page)
    dlg.selectPage(OptionsDialog::PageIRC);
    QStackedWidget* stack = stackOf(dlg);
    QWidget* top = nullptr;
    for (QObject* child : stack->children())
        if (auto* w = qobject_cast<QWidget*>(child))
            top = w;
    QVERIFY(top && stack->indexOf(top) < 0);
}

void TestOptionsDialogSizing::searchWithoutMatchKeepsEveryPage()
{
    OptionsDialog dlg(nullptr, nullptr);
    auto* search = dlg.findChild<OptionsSearch*>();
    auto* sidebar = dlg.findChild<AccordionSidebar*>();
    dlg.selectPage(OptionsDialog::PageIRC);
    search->search(QStringLiteral("zqxjwv"));
    QVERIFY(search->matchingPages().isEmpty());
    for (int id : sidebar->itemIds())
        QVERIFY2(!sidebar->isItemHidden(id), pageName(id));
    QCOMPARE(sidebar->currentItemId(), int(OptionsDialog::PageIRC));
}

/// Enter in the box goes to the next match, never to the default OK button.
void TestOptionsDialogSizing::searchEnterStepsPagesNotOk()
{
    OptionsDialog dlg(nullptr, nullptr);
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    auto* search = dlg.findChild<OptionsSearch*>();
    auto* sidebar = dlg.findChild<AccordionSidebar*>();
    auto* edit = dlg.findChild<QLineEdit*>(QStringLiteral("optionsSearch"));
    QVERIFY(search && edit);

    search->search(QStringLiteral("connection"));
    const QList<int> pages = search->matchingPages();
    QVERIFY(pages.size() > 1);
    const int before = sidebar->currentItemId();
    QTest::keyClick(edit, Qt::Key_Return);
    QVERIFY(dlg.isVisible());
    QVERIFY(sidebar->currentItemId() != before);
    QVERIFY(pages.contains(sidebar->currentItemId()));

    QTest::keyClick(edit, Qt::Key_Escape);
    QVERIFY(dlg.isVisible());
    QVERIFY(edit->text().isEmpty());
    dlg.reject();
}

/// Issue #284: "enabled" in a tooltip's prose must not light up a control while visible
/// text matches elsewhere; a word found only in tooltips still finds the control.
void TestOptionsDialogSizing::searchTooltipOnlyAsFallback()
{
    // the Randomize ports row is an extended control
    const bool extControls = thePrefs.showExtControls();
    const auto restore = qScopeGuard([extControls] { thePrefs.setShowExtControls(extControls); });
    thePrefs.setShowExtControls(true);

    OptionsDialog dlg(nullptr, nullptr);
    auto* search = dlg.findChild<OptionsSearch*>();
    const auto randomPorts = [&] {
        for (auto* box : stackOf(dlg)->widget(OptionsDialog::PageConnection)->findChildren<QCheckBox*>())
            if (box->text().startsWith(QStringLiteral("Randomize ports")))
                return box;
        return static_cast<QCheckBox*>(nullptr);
    };
    QCheckBox* box = randomPorts();
    QVERIFY(box && box->toolTip().contains(QStringLiteral("enabled")));

    search->search(QStringLiteral("enabled"));
    QVERIFY(!search->matchingPages().isEmpty());
    QVERIFY(!search->highlightedWidgets(OptionsDialog::PageConnection).contains(box));

    search->search(QStringLiteral("forward the whole range"));
    QVERIFY(search->highlightedWidgets(OptionsDialog::PageConnection).contains(box));
}

/// The Uploads page's rows sit at the leading edge, the keyword list takes the full width;
/// a right-to-left language mirrors both.
void TestOptionsDialogSizing::uploadsPageIsLeftAlignedAndMirrored()
{
    OptionsDialog dlg(nullptr, nullptr);
    dlg.selectPage(OptionsDialog::PageUploads);
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    auto* page = stackOf(dlg)->widget(OptionsDialog::PageUploads)->findChild<UploadsPage*>();
    if (!page)
        page = qobject_cast<UploadsPage*>(stackOf(dlg)->widget(OptionsDialog::PageUploads));
    QVERIFY(page);

    for (const bool rtl : {false, true}) {
        dlg.setLayoutDirection(rtl ? Qt::RightToLeft : Qt::LeftToRight);
        QTest::qWait(50);
        // distance to the leading/trailing edge of the group
        const auto lead = [rtl](const QWidget* w) {
            return rtl ? w->parentWidget()->width() - 1 - w->geometry().right() : w->x();
        };
        const auto trail = [rtl](const QWidget* w) {
            return rtl ? w->x() : w->parentWidget()->width() - 1 - w->geometry().right();
        };
        const auto forms = page->findChildren<QFormLayout*>();
        QCOMPARE(forms.size(), 2);
        for (const QFormLayout* form : forms)
            for (int row = 0; row < form->rowCount(); ++row) {
                const QWidget* label = form->itemAt(row, QFormLayout::LabelRole)->widget();
                const QWidget* field = form->itemAt(row, QFormLayout::FieldRole)->widget();
                QVERIFY2(lead(label) < 40, qPrintable(QString::number(lead(label))));
                if (qobject_cast<const QLineEdit*>(field))
                    QVERIFY2(trail(field) < 40, qPrintable(QString::number(trail(field))));
                else
                    QVERIFY2(trail(field) > 100, qPrintable(QString::number(trail(field))));
            }
        if (const QString dir = qEnvironmentVariable("EMULE_TEST_GRABS"); !dir.isEmpty())
            dlg.grab().save(dir + (rtl ? QStringLiteral("/uploads-rtl.png") : QStringLiteral("/uploads.png")));
    }
}

/// #336: an empty answer shows all off and the URL filled in; what is set goes out again
void TestOptionsDialogSizing::btSecurityPageLoadsAndSaves()
{
#ifdef EMULE_HAVE_BITTORRENT
    const auto sent = [](const BtSecurityPage& page) {
        Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
        page.appendTo(req);
        QCborMap out;
        for (int i = 0; i + 1 < req.fieldCount(); i += 2)
            out.insert(req.field(i).toString(), req.field(i + 1));
        return out;
    };
    BtSecurityPage page(nullptr, nullptr);
    QSignalSpy changed(&page, &BtSecurityPage::changed);
    page.load({});
    const QCborMap off = sent(page);
    QCOMPARE(off.size(), 7);
    QCOMPARE(off.value(QStringLiteral("btAntiLeechSkipPrivate")), QCborValue(true));
    for (const auto* key : {"btAntiLeech", "btBanLeecherClients", "btIpFilter", "btIpFilterAutoUpdate"})
        QCOMPARE(off.value(QLatin1StringView(key)), QCborValue(false));
    QCOMPARE(off.value(QStringLiteral("btIpFilterUrl")).toString(), QString(Preferences::kDefaultBtIpFilterUrl));
    QCOMPARE(off.value(QStringLiteral("btIpFilterUpdateDays")).toInteger(), Preferences::kDefaultBtIpFilterUpdateDays);

    const QCborMap on{{QStringLiteral("btAntiLeechSkipPrivate"), false}, {QStringLiteral("btAntiLeech"), true},
                      {QStringLiteral("btBanLeecherClients"), true},
                      {QStringLiteral("btIpFilter"), true}, {QStringLiteral("btIpFilterAutoUpdate"), true},
                      {QStringLiteral("btIpFilterUrl"), QStringLiteral("https://example.org/l.txt")},
                      {QStringLiteral("btIpFilterUpdateDays"), 48}};
    page.load(on);
    QCOMPARE(sent(page).toVariantMap(), on.toVariantMap());   // any order
    QVERIFY(changed.isEmpty());   // loading is no edit
    for (auto* box : page.findChildren<QCheckBox*>())
        box->toggle();   // a click is lost on the box the list switch disables
    QCOMPARE(changed.count(), 5);
#endif
}

void TestOptionsDialogSizing::automationPageLoadsAndSaves()
{
    const auto sent = [](const AutomationPage& page) {
        Ipc::IpcMessage req(Ipc::IpcMsgType::SetPreferences);
        page.appendTo(req);
        QCborMap out;
        for (int i = 0; i + 1 < req.fieldCount(); i += 2)
            out.insert(req.field(i).toString(), req.field(i + 1));
        return out;
    };
    AutomationPage page(true, nullptr);
    QSignalSpy changed(&page, &AutomationPage::changed);
    page.load({});
    QCOMPARE(sent(page).value(QStringLiteral("completionCommandEnabled")), QCborValue(false));
    QCOMPARE(sent(page).value(QStringLiteral("completionCommandNetworks")).toInteger(), 31);
    const QCborMap on{{QStringLiteral("completionCommandEnabled"), true},
                      {QStringLiteral("completionCommand"), QStringLiteral("/x \"%F\"")},
                      {QStringLiteral("completionCommandNetworks"), 20}};
    page.load(on);
    QCOMPARE(sent(page).toVariantMap(), on.toVariantMap());
    QVERIFY(changed.isEmpty());
    for (auto* box : page.findChildren<QCheckBox*>())
        box->toggle();
    QCOMPARE(changed.count(), 5);
    QCOMPARE(sent(page).value(QStringLiteral("completionCommandNetworks")).toInteger(), 11);

    // right after Scheduler in the sidebar
    OptionsDialog dlg(nullptr, nullptr);
    dlg.selectPage(OptionsDialog::PageAutomation);
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    QVERIFY(dlg.findChild<AutomationPage*>()->isVisible());
    if (const QString dir = qEnvironmentVariable("EMULE_TEST_GRABS"); !dir.isEmpty())
        dlg.grab().save(dir + QStringLiteral("/automation.png"));
}

/// The core drops a stored key or password when its address changes: the empty field says so
void TestOptionsDialogSizing::aMovedAddressAsksForTheSecretAgain()
{
    testing::MockCore core;
    core.onRequest = [&core](const Ipc::IpcMessage& m) {
        if (m.type() == Ipc::IpcMsgType::GetIndexers)
            core.reply(m, QCborArray{QCborMap{{QStringLiteral("name"), QStringLiteral("One")},
                                              {QStringLiteral("url"), QStringLiteral("https://a.test/api")},
                                              {QStringLiteral("hasApiKey"), true}}});
        else if (m.type() == Ipc::IpcMsgType::GetNewsServers)
            core.reply(m, QCborArray{QCborMap{{QStringLiteral("accountId"), QStringLiteral("id1")},
                                              {QStringLiteral("host"), QStringLiteral("news.a.test")},
                                              {QStringLiteral("port"), 563},
                                              {QStringLiteral("tls"), 1},
                                              {QStringLiteral("hasPassword"), true}}});
        else
            core.reply(m);
    };
    QVERIFY(core.listen());
    IpcClient ipc;
    ipc.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY(ipc.isConnected());
    OptionsDialog dlg(&ipc, nullptr);
    auto* url = dlg.findChild<QLineEdit*>(QStringLiteral("indexerUrl"));
    auto* key = dlg.findChild<QLineEdit*>(QStringLiteral("indexerKey"));
    auto* host = dlg.findChild<QLineEdit*>(QStringLiteral("usenetHost"));
    auto* pass = dlg.findChild<QLineEdit*>(QStringLiteral("usenetPassword"));
    auto* tls = dlg.findChild<QComboBox*>(QStringLiteral("usenetTls"));
    QVERIFY(url && key && host && pass && tls);
    QTRY_COMPARE(url->text(), QStringLiteral("https://a.test/api"));
    QTRY_COMPARE(host->text(), QStringLiteral("news.a.test"));

    const QString kept = key->placeholderText();
    const QString moved = OptionsDialog::tr("(new address: please enter the key again)");
    QVERIFY(!kept.isEmpty() && kept != moved);
    url->setText(QStringLiteral("https://A.test:443/other"));   // same origin
    QCOMPARE(key->placeholderText(), kept);
    for (const char* other : {"http://a.test/api", "https://b.test/api", "https://a.test:8443/api"}) {
        url->setText(QLatin1StringView(other));
        QCOMPARE(key->placeholderText(), moved);
    }

    const QString unchanged = pass->placeholderText();
    QCOMPARE(unchanged, OptionsDialog::tr("(unchanged)"));
    tls->setCurrentIndex(2);   // STARTTLS: still encrypted, another port
    QCOMPARE(pass->placeholderText(), unchanged);
    tls->setCurrentIndex(0);
    QCOMPARE(pass->placeholderText(), OptionsDialog::tr("(please enter the password again)"));
    tls->setCurrentIndex(1);
    host->setText(QStringLiteral("news.b.test"));
    QCOMPARE(pass->placeholderText(), OptionsDialog::tr("(new address: please enter the password again)"));

    // saved with a key typed: the new address is the baseline, the old one is another
    key->setText(QStringLiteral("k2"));
    dlg.saveIndexers();      // not Apply: it also changes system settings
    dlg.saveNewsServers();
    QTRY_COMPARE(core.count(Ipc::IpcMsgType::SetIndexers), 1);
    QTRY_COMPARE(pass->placeholderText(), OptionsDialog::tr("(none set)"));   // dropped by the core
    key->clear();
    QCOMPARE(key->placeholderText(), kept);
    url->setText(QStringLiteral("https://a.test/api"));
    QCOMPARE(key->placeholderText(), moved);
}

namespace {

/// Answers what Options asks: two settings and one row per list
void answerOptions(testing::MockCore& core)
{
    core.onRequest = [&core](const Ipc::IpcMessage& m) {
        const QCborMap named{{QStringLiteral("name"), QStringLiteral("One")}};
        switch (m.type()) {
        case Ipc::IpcMsgType::GetPreferences: {
            QCborMap prefs = thePrefs.toIpcMap();
            prefs.insert(QStringLiteral("nick"), QStringLiteral("core nick"));
            prefs.insert(QStringLiteral("maxConnections"), 777);
            core.reply(m, prefs);
            break;
        }
        case Ipc::IpcMsgType::GetIndexers:
        case Ipc::IpcMsgType::GetNewsServers:
        case Ipc::IpcMsgType::GetIndexerFeeds:
            core.reply(m, QCborArray{named});
            break;
        case Ipc::IpcMsgType::GetSchedules:
            core.reply(m, QCborMap{{QStringLiteral("enabled"), true},
                                   {QStringLiteral("schedules"),
                                    QCborArray{QCborMap{{QStringLiteral("title"), QStringLiteral("Night")}}}}});
            break;
        default:
            core.reply(m);
        }
    };
}

QStringList sentKeys(const Ipc::IpcMessage& m)
{
    QStringList keys;
    for (int i = 0; i + 1 < m.fieldCount(); i += 2)
        keys << m.fieldString(i);
    return keys;
}

} // namespace

// Report 109: OK without a core changed the GUI's copy only, and said nothing
void TestOptionsDialogSizing::editsWithoutACoreAreNotSavedButKept()
{
    testing::MockCore core;
    answerOptions(core);
    QVERIFY(core.listen());
    IpcClient ipc;
    ipc.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY(ipc.isConnected());
    OptionsDialog dlg(&ipc, nullptr);
    QCOMPARE(dlg.m_nickEdit->text(), QStringLiteral("core nick"));
    QTRY_VERIFY(dlg.m_schedulesLoaded && dlg.m_newsServersLoaded && dlg.m_indexersLoaded && dlg.m_feedsLoaded);
    QVERIFY(!dlg.hasUnsavedCoreChanges());
    QVERIFY(!dlg.m_applyBtn->isEnabled());   // loading the lists is no edit

    core.dropClient();
    QTRY_VERIFY(!ipc.isConnected());
    QVERIFY(dlg.sendCoreSettings());   // nothing to save: OK may close
    const QString before = thePrefs.nick();
    dlg.m_nickEdit->setText(QStringLiteral("typed"));
    QVERIFY(!dlg.sendCoreSettings());
    QCOMPARE(thePrefs.nick(), before);
    dlg.m_nickEdit->setText(QStringLiteral("core nick"));
    QVERIFY(dlg.sendCoreSettings());
    dlg.m_indexerNameEdit->setText(QStringLiteral("Two"));   // a list counts too
    QVERIFY(!dlg.sendCoreSettings());
    dlg.m_nickEdit->setText(QStringLiteral("typed"));

    if (!ipc.isConnected())
        ipc.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(ipc.isConnected(), 15000);
    QCOMPARE(dlg.m_nickEdit->text(), QStringLiteral("typed"));
    QVERIFY(dlg.sendCoreSettings());
    QTRY_COMPARE(core.count(Ipc::IpcMsgType::SetPreferences), 1);
    QVERIFY(sentKeys(core.last(Ipc::IpcMsgType::SetPreferences)).contains(QStringLiteral("maxConnections")));
}

// Opened without a core, OK after the reconnect: old GUI values and empty lists went out
void TestOptionsDialogSizing::aReconnectNeverWipesTheCoresLists()
{
    testing::MockCore core;
    answerOptions(core);
    QVERIFY(core.listen());
    IpcClient ipc;
    OptionsDialog clean(&ipc, nullptr);
    OptionsDialog edited(&ipc, nullptr);
    edited.m_nickEdit->setText(QStringLiteral("typed"));
    edited.m_applyBtn->setEnabled(true);
    edited.m_newsServers.append(QCborMap{{QStringLiteral("name"), QStringLiteral("Mine")}});

    ipc.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY(ipc.isConnected());
    // before the lists arrived: not sent
    edited.saveSchedulerData();
    edited.saveNewsServers();
    edited.saveIndexers();
    edited.saveFeeds();
    QTRY_VERIFY(edited.m_schedulesLoaded && edited.m_newsServersLoaded && edited.m_indexersLoaded && edited.m_feedsLoaded);
    for (const auto type : {Ipc::IpcMsgType::SaveSchedules, Ipc::IpcMsgType::SetNewsServers,
                            Ipc::IpcMsgType::SetIndexers, Ipc::IpcMsgType::SetIndexerFeeds})
        QCOMPARE(core.count(type), 0);

    // untouched: follows the core
    QTRY_COMPARE(clean.m_nickEdit->text(), QStringLiteral("core nick"));
    QCOMPARE(clean.m_maxConnectionsSpin->value(), 777);

    // edited: only the edit goes out, a row typed offline joins the core's
    QCOMPARE(edited.m_nickEdit->text(), QStringLiteral("typed"));
    QVERIFY(edited.sendCoreSettings());
    QTRY_COMPARE(core.count(Ipc::IpcMsgType::SetPreferences), 1);
    QCOMPARE(sentKeys(core.last(Ipc::IpcMsgType::SetPreferences)), QStringList{QStringLiteral("nick")});
    QCOMPARE(edited.m_newsServers.size(), 2);
    edited.saveNewsServers();
    QTRY_COMPARE(core.count(Ipc::IpcMsgType::SetNewsServers), 1);
    QCOMPARE(core.last(Ipc::IpcMsgType::SetNewsServers).fieldArray(0).size(), 2);
}

void TestOptionsDialogSizing::aFailedCoreSaveIsReported()
{
    const auto reply = [](const QCborMap& map) { return Ipc::IpcMessage::makeResult(1, true, map); };
    const QString file = QStringLiteral("/config/preferences.yml");
    QVERIFY(prefSaveProblem(reply({{QStringLiteral("saved"), true}})).isEmpty());
    QVERIFY(prefSaveProblem(reply({{QStringLiteral("saved"), false}, {QStringLiteral("preferencesFile"), file}}))
                .contains(file));
    QVERIFY(!prefSaveProblem(Ipc::IpcMessage{}).isEmpty());   // connection dropped
}

void TestOptionsDialogSizing::ratioNoteFollowsTheUpload()
{
    QVERIFY(ratioNote(0, true).isEmpty());
    QVERIFY(ratioNote(12, true).contains(QStringLiteral("1:4")));
    QVERIFY(ratioNote(25, true).contains(QStringLiteral("1:10")));
    QVERIFY(ratioNote(25, false) != ratioNote(25, true));
}

// Pair Phone: public rooms checked, private and anonymous ones not, no more than the code takes
void TestOptionsDialogSizing::pairPhoneTakesRoomIdentities()
{
    PhonePairTunnel tunnel;
    tunnel.nodeId = QString(32, u'a');
    tunnel.pairSecret = QString(32, u'b');
    tunnel.friendLink = QStringLiteral("ed3k:friend?key=") + QString(52, u'c');
    tunnel.published = true;
    QCborArray rows;
    QCborMap codes;
    const auto room = [&](const QString& id, bool isPrivate, const char* key) {
        rows.append(QCborMap{{QStringLiteral("room"), id}, {QStringLiteral("title"), id}, {QStringLiteral("private"), isPrivate},
                             {QStringLiteral("key"), QString::fromLatin1(key)}});
        codes[id] = QString(id + QString(200, u'x'));
    };
    room(QStringLiteral("secret"), true, "Node");
    room(QStringLiteral("hidden"), false, "Anonymous");
    for (int i = 0; i < 6; ++i)
        room(QStringLiteral("public%1").arg(i), false, "Node");
    rows.append(QCborMap{{QStringLiteral("room"), QStringLiteral("nokey")}});
    const auto rooms = PhonePairDialog::roomsOf(rows, codes);
    QCOMPARE(rooms.size(), 8);   // without a key there is nothing to give

    PhonePairDialog dlg(QStringLiteral("token"), tunnel, rooms);
    auto* list = dlg.findChild<QListWidget*>(QStringLiteral("pairRooms"));
    auto* full = dlg.findChild<QLabel*>(QStringLiteral("pairRoomsFull"));
    QVERIFY(list && full);
    int checked = 0;
    for (int i = 0; i < list->count(); ++i) {
        const bool on = list->item(i)->checkState() == Qt::Checked;
        checked += on;
        QVERIFY(!on || list->item(i)->text().startsWith(QLatin1String("public")));
    }
    QVERIFY2(checked >= 3 && checked < 6, qPrintable(QString::number(checked)));
    QVERIFY(dlg.link().size() <= QrLinkDialog::kMaxLink);
    QVERIFY(!dlg.link().contains(QLatin1String("secret")) && !dlg.link().contains(QLatin1String("hidden")));
    // full: one more is refused, another out makes room
    auto* secret = list->item(6);
    QVERIFY(secret->text().startsWith(QLatin1String("secret")));
    secret->setCheckState(Qt::Checked);
    QCOMPARE(secret->checkState(), Qt::Unchecked);
    QVERIFY(!full->isHidden());
    list->item(0)->setCheckState(Qt::Unchecked);
    QVERIFY(full->isHidden() && !dlg.link().contains(QLatin1String("public0")));
    secret->setCheckState(Qt::Checked);
    QVERIFY(dlg.link().contains(QLatin1String("secret")));
    if (const QString shot = qEnvironmentVariable("TST_SHOT"); !shot.isEmpty()) {
        dlg.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dlg));
        dlg.grab().save(shot);
    }
    // no rooms: the pairing alone
    PhonePairDialog plain(QStringLiteral("token"), tunnel, {});
    QVERIFY(!plain.findChild<QListWidget*>(QStringLiteral("pairRooms")));
    QVERIFY(!plain.link().contains(QLatin1String("&i=")));
}

QTEST_MAIN(TestOptionsDialogSizing)
#include "tst_OptionsDialogSizing.moc"

