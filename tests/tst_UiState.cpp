/// @file tst_UiState.cpp
/// @brief uistate.yml round-trip of the search/transfer keys, and the one-time
///        import from the platform QSettings store older builds wrote (issue #25).

#include "app/UiState.h"
#include "utils/FileDialogs.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/DateTimeFormat.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QHeaderView>
#include <QMainWindow>
#include <QScreen>
#include <QSplitter>
#include <QStandardItemModel>
#include <QTreeView>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;

class tst_UiState : public QObject {
    Q_OBJECT

private slots:
    void hosterRenew_roundTrip();
    void initTestCase();

    void roundTrip_searchAndTransferKeys();
    void closedRoomTabs_roundTrip();
    void closedSidebars_roundTripAndLegacy();
    void fallbacks_whenNeverSaved();
    void language_roundTripAndFallback();
    void dateFormat_roundTripAndModes();
    void mainAlwaysOnTop_roundTrip();
    void portableMode_roundTrip();
    void remoteCore_roundTripAndClear();
    void legacyStore_importedThenRemoved();
    void legacyStore_yamlValueWins();
    void headerState_newColumnsStayMovable();
    void mainWindowPosition_roundTrip();
    void mainWindowPosition_neverShownKeepsSaved();
    void mainWindowPosition_staysReachable();
    void mainWindowPosition_sameScreensUnchanged();
    void mainWindowPosition_offScreenRoundTrip();
    void mainWindowPosition_x11WindowManager_data();
    void mainWindowPosition_x11WindowManager();
    void mainWindowPosition_x11MinimizedStartKeepsSaved();
    void dialogSizes_roundTripAndClear();
    void dialogSizes_legacyOptionsKeysImported();
    void dialogFolders_perDialog();
    void dialogFolders_legacySaveDirImported();
    void serverHorzSplitter_roundTrip();
    void lowIdHintDisabled_reachesDiskWithoutExplicitSave();
    void lowIdHintDisabled_survivesStaleSecondWindow();
    void notePorts_bringsLowIdHintBack();
    void notePorts_whatIsNoChange();
    void notePorts_undoneTickStaysUndone();

private:
    QTemporaryDir m_legacyDir;   ///< stands in for ~/.config
};

void tst_UiState::portableMode_roundTrip()
{
    const QTemporaryDir dir;
    const QMap<QString, QString> replaced{
        {QStringLiteral("magnet/shell/open/command/."), QStringLiteral("\"C:\\Other App\\x.exe\" \"%1\"")},
        {QStringLiteral("magnet/URL Protocol"), QString()}};
    UiState saved;
    QVERIFY(!saved.portableMode());   // off unless chosen
    saved.setPortableMode(true);
    saved.setReplacedAssociations(replaced);
    saved.save(dir.path());
    BackgroundFileWriter::instance().flush();

    UiState loaded;
    loaded.load(dir.path());
    QVERIFY(loaded.portableMode());
    QCOMPARE(loaded.replacedAssociations(), replaced);
}

void tst_UiState::initTestCase()
{
    QVERIFY(m_legacyDir.isValid());
    QCoreApplication::setOrganizationName(QStringLiteral("eMule"));
    QCoreApplication::setApplicationName(QStringLiteral("GUI"));
    // Same code path on every OS, and never the real plist / registry / ~/.config
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_legacyDir.path());
}

void tst_UiState::closedSidebars_roundTripAndLegacy()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QVERIFY(!s.sidebarClosed(QStringLiteral("torrents")));
        s.setSidebarClosed(QStringLiteral("torrents"), true);
        s.save();
    }
    {
        UiState r;
        r.load(cfg.path());
        QVERIFY(r.sidebarClosed(QStringLiteral("torrents")));
        QVERIFY(!r.sidebarClosed(QStringLiteral("transfers")));
    }
    // the key of the time only Transfers had one
    QTemporaryDir old;
    QFile f(old.filePath(QStringLiteral("uistate.yml")));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("showDownloadToolbar: false\n");
    f.close();
    UiState r;
    r.load(old.path());
    QVERIFY(r.sidebarClosed(QStringLiteral("transfers")));
    QVERIFY(!r.sidebarClosed(QStringLiteral("torrents")));
}

void tst_UiState::roundTrip_searchAndTransferKeys()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        s.setSearchLastMethod(1);
        s.setHiddenSearchMethods({0, 5});
        s.setSearchHistory({QStringLiteral("ubuntu"), QStringLiteral("a, b: \"c\"")});
        s.setTransferViews(2, 3);
        s.save();
    }
    UiState r;
    r.load(cfg.path());
    QCOMPARE(r.searchLastMethod(9), 1);
    QCOMPARE(r.hiddenSearchMethods(), (QList<int>{0, 5}));
    QCOMPARE(r.searchHistory(), (QStringList{QStringLiteral("ubuntu"), QStringLiteral("a, b: \"c\"")}));
    QCOMPARE(r.transferTopView(9), 2);
    QCOMPARE(r.transferBottomView(9), 3);
}

// a closed ed3k room tab stays closed after a restart, until it is opened again
void tst_UiState::closedRoomTabs_roundTrip()
{
    const QString a(32, u'1');   // all digits: must not come back as a number
    const QString b = QStringLiteral("00e5abcdef");
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        s.setRoomTabClosed(a, true);
        s.setRoomTabClosed(b, true);
        s.save();
    }
    {
        UiState s;
        s.load(cfg.path());
        QVERIFY(s.roomTabClosed(a));
        QVERIFY(s.roomTabClosed(b));
        s.setRoomTabClosed(a, false);
        s.save();
    }
    UiState r;
    r.load(cfg.path());
    QVERIFY(!r.roomTabClosed(a));
    QVERIFY(r.roomTabClosed(b));
}

void tst_UiState::fallbacks_whenNeverSaved()
{
    QTemporaryDir cfg;
    UiState s;
    s.load(cfg.path());
    QCOMPARE(s.searchLastMethod(3), 3);
    QVERIFY(s.hiddenSearchMethods().isEmpty());
    QCOMPARE(s.transferTopView(0), 0);
    QCOMPARE(s.transferBottomView(1), 1);
    QVERIFY(s.searchHistory().isEmpty());
}

void tst_UiState::hosterRenew_roundTrip()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QVERIFY(s.hosterRenewAsk());   // default on
        QCOMPARE(s.hosterRenewAsked(QStringLiteral("a.example")), qint64(0));
        s.setHosterRenewAsk(false);
        s.setHosterRenewAsked(QStringLiteral("a.example"), 1798190843);
        s.save();
    }
    UiState r;
    r.load(cfg.path());
    QVERIFY(!r.hosterRenewAsk());
    QCOMPARE(r.hosterRenewAsked(QStringLiteral("a.example")), qint64(1798190843));
}

// #75: the GUI's own copy, "" (system default) kept apart from never chosen
void tst_UiState::language_roundTripAndFallback()
{
    const QString prefsLang = QStringLiteral("zh_CN");
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QCOMPARE(s.language(prefsLang), prefsLang);   // unset: preferences.yml's
        s.setLanguage(QStringLiteral("en_US"));
        s.save();
    }
    {
        UiState r;
        r.load(cfg.path());
        QCOMPARE(r.language(prefsLang), QStringLiteral("en_US"));
        r.setLanguage(QString());
        r.save();
    }
    UiState r;
    r.load(cfg.path());
    QCOMPARE(r.language(prefsLang), QString());
}

// #250: Display › Date format, GUI-only like the language
void tst_UiState::dateFormat_roundTripAndModes()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QCOMPARE(s.dateFormat(), 0);   // OS locale by default
        s.setDateFormat(2);
        s.save();
    }
    UiState r;
    r.load(cfg.path());
    QCOMPARE(r.dateFormat(), 2);
    QCOMPARE(dateFormatModeFromInt(7), DateFormatMode::System);

    const QDateTime dt(QDate(2026, 1, 11), QTime(9, 5, 7));
    setDateFormat(DateFormatMode::Iso, QString());
    QCOMPARE(toDisplayString(dt), QStringLiteral("2026-01-11 09:05:07"));
    QCOMPARE(toDisplayString(dt.date()), QStringLiteral("2026-01-11"));
    setDateFormat(DateFormatMode::Language, QStringLiteral("de_DE"));
    QCOMPARE(toDisplayString(dt), QLocale(QStringLiteral("de_DE")).toString(dt, QLocale::ShortFormat));
    QCOMPARE(dateFormatSample(DateFormatMode::Language, QStringLiteral("en_GB"), dt),
             QLocale(QStringLiteral("en_GB")).toString(dt, QLocale::ShortFormat));
    setDateFormat(DateFormatMode::System, QString());
    QCOMPARE(toDisplayString(dt), QLocale().toString(dt, QLocale::ShortFormat));
}

// Tray menu "Always on Top": off unless chosen, kept across starts
// A remote core picked in the GUI is there at the next start, until a local one is picked
void tst_UiState::remoteCore_roundTripAndClear()
{
    QTemporaryDir cfg;
    const RemoteCore core{QStringLiteral("192.0.2.7"), 4799, QStringLiteral("00123456")};
    {
        UiState s;
        s.load(cfg.path());
        QVERIFY(s.remoteCore().host.isEmpty());
        s.setRemoteCore(core);   // no save(): on disk at once
    }
    BackgroundFileWriter::instance().flush();
#ifndef Q_OS_WIN
    const auto others = QFile::ReadGroup | QFile::ReadOther;
    QVERIFY(!(QFile::permissions(cfg.filePath(QStringLiteral("uistate.yml"))) & others));   // token
#endif
    UiState r;
    r.load(cfg.path());
    QVERIFY(r.remoteCore() == core);
    r.setRemoteCore({});
    UiState again;
    again.load(cfg.path());
    QVERIFY(again.remoteCore().host.isEmpty());
}

void tst_UiState::mainAlwaysOnTop_roundTrip()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QVERIFY(!s.mainAlwaysOnTop());
        s.setMainAlwaysOnTop(true);
        s.save();
    }
    UiState r;
    r.load(cfg.path());
    QVERIFY(r.mainAlwaysOnTop());
}

// #339: the window reopens where it was closed
void tst_UiState::mainWindowPosition_roundTrip()
{
    QTemporaryDir cfg;
    const QRect avail = QGuiApplication::primaryScreen()->availableGeometry();
    const QRect wanted(avail.topLeft() + QPoint(60, 90), QSize(420, 310));
    QRect closedAt;
    {
        UiState s;
        s.load(cfg.path());
        QMainWindow w;
        s.bindMainWindow(&w);
        w.setGeometry(wanted);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        closedAt = w.geometry();
        s.captureMainWindow(&w);
        s.save();
    }
    UiState r;
    r.load(cfg.path());
    QMainWindow w;
    r.bindMainWindow(&w);
    w.show();
    QVERIFY(QTest::qWaitForWindowExposed(&w));
    QCOMPARE(w.geometry(), closedAt);
}

// Started in the tray and quit there: no position of its own to save
void tst_UiState::mainWindowPosition_neverShownKeepsSaved()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QMainWindow w;
        s.bindMainWindow(&w);
        s.captureMainWindow(&w);
        s.save();
    }
    BackgroundFileWriter::instance().flush();
    QFile f(cfg.filePath(QStringLiteral("uistate.yml")));
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(!f.readAll().contains("windowX"));
}

void tst_UiState::mainWindowPosition_staysReachable()
{
    const QRect left(-1920, 0, 1920, 1080);
    const QRect main(0, 0, 1440, 900);
    const auto at = [](const QRect& saved, const QList<QRect>& screens) {
        return UiState::reachableWindowRect(saved, screens, 30);
    };
    const QRect second(-1500, 100, 900, 600);
    QCOMPARE(at(second, {main, left}), std::optional(second));
    QCOMPARE(at(second, {main}), std::nullopt);              // screen unplugged
    const QRect halfOut(1200, 100, 900, 600);
    QCOMPARE(at(halfOut, {main}), std::optional(halfOut));   // put there on purpose
    // Title bar out of reach: moved in
    QCOMPARE(at({100, -200, 900, 600}, {main}), std::optional(QRect(100, 30, 900, 600)));
    QCOMPARE(at({1420, 100, 900, 600}, {main}), std::optional(QRect(540, 100, 900, 600)));
    // Larger than the screen: top left stays visible
    QCOMPARE(at({-50, -100, 2000, 1500}, {main}), std::optional(QRect(0, 30, 2000, 1500)));
}

// #339: left partly off screen on purpose, the program must not know better
void tst_UiState::mainWindowPosition_sameScreensUnchanged()
{
    const QRect main(0, 0, 1440, 900);
    const QList<int> layout{0, 0, 1440, 900};
    const QList<int> two{-1920, 0, 1920, 1080, 0, 0, 1440, 900};
    const auto at = [&](const QRect& saved, const QList<int>& savedLayout) {
        return UiState::restoredWindowRect(saved, savedLayout, layout, {main}, 30);
    };
    const QRect above(100, -200, 900, 600);   // title bar over the top edge
    const QRect sliver(1420, 100, 900, 600);  // 20 px left at the side
    QCOMPARE(at(above, layout), std::optional(above));
    QCOMPARE(at(sliver, layout), std::optional(sliver));
    // Only the title bar left at the bottom
    const QRect below(100, 910, 900, 600);
    QCOMPARE(at(below, layout), std::optional(below));
    // Screens changed, or saved by an older build: moved in
    for (const QList<int>& other : {two, QList<int>{}}) {
        QCOMPARE(at(above, other), std::optional(QRect(100, 30, 900, 600)));
        QCOMPARE(at(sliver, other), std::optional(QRect(540, 100, 900, 600)));
    }
    // Nothing visible: never restored, same screens or not
    QCOMPARE(at({3000, 100, 900, 600}, layout), std::nullopt);
    QCOMPARE(at({3000, 100, 900, 600}, two), std::nullopt);
}

// Through uistate.yml. Not shown: a window manager may have its own say
void tst_UiState::mainWindowPosition_offScreenRoundTrip()
{
    const QRect avail = QGuiApplication::primaryScreen()->availableGeometry();
    const QRect saved(avail.right() - 19, avail.top() + 90, 420, 310);
    const auto reopenedAt = [&](const QList<int>& layout) {
        QTemporaryDir cfg;
        QStringList numbers;
        for (int v : layout)
            numbers << QString::number(v);
        QFile f(cfg.filePath(QStringLiteral("uistate.yml")));
        if (!f.open(QIODevice::WriteOnly))
            return QRect();
        f.write(QStringLiteral("windowWidth: %1\nwindowHeight: %2\nwindowX: %3\nwindowY: %4\n"
                               "windowScreens: [%5]\n")
                    .arg(saved.width()).arg(saved.height()).arg(saved.x()).arg(saved.y())
                    .arg(numbers.join(QStringLiteral(", "))).toUtf8());
        f.close();
        {
            UiState s;
            s.load(cfg.path());
            s.save();   // the layout must survive a rewrite
        }
        BackgroundFileWriter::instance().flush();
        UiState r;
        r.load(cfg.path());
        QMainWindow w;
        r.bindMainWindow(&w);
        return w.geometry();
    };
    QCOMPARE(reopenedAt(UiState::screenLayout()), saved);
    if (QGuiApplication::screens().size() == 1)   // else the rest may be on the next screen
        QCOMPARE(reopenedAt({0, 0, 1, 1}).right(), avail.right());
}

// Needs a real window manager (X11): QT_QPA_PLATFORM=xcb, offscreen has none.
// KWin, Xfwm4, Openbox; Mutter and Metacity refuse the position, so these fail there
static void writeWindowState(const QString& dir, const QRect& saved)
{
    QStringList numbers;
    for (int v : UiState::screenLayout())
        numbers << QString::number(v);
    QFile f(QDir(dir).filePath(QStringLiteral("uistate.yml")));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QStringLiteral("windowWidth: %1\nwindowHeight: %2\nwindowX: %3\nwindowY: %4\n"
                           "windowScreens: [%5]\n")
                .arg(saved.width()).arg(saved.height()).arg(saved.x()).arg(saved.y())
                .arg(numbers.join(QStringLiteral(", "))).toUtf8());
}

void tst_UiState::mainWindowPosition_x11WindowManager_data()
{
    QTest::addColumn<QPoint>("pos");
    const QRect a = QGuiApplication::primaryScreen()->availableGeometry();
    QTest::newRow("inside") << a.topLeft() + QPoint(60, 90);
    QTest::newRow("right") << QPoint(a.right() - 200, a.top() + 90);
    QTest::newRow("left") << QPoint(a.left() - 300, a.top() + 90);
    QTest::newRow("bottom") << QPoint(a.left() + 60, a.bottom() - 100);
    QTest::newRow("top") << QPoint(a.left() + 60, a.top() - 100);
}

void tst_UiState::mainWindowPosition_x11WindowManager()
{
    if (QGuiApplication::platformName() != QLatin1String("xcb"))
        QSKIP("X11 only");
    QFETCH(QPoint, pos);
    const QRect saved(pos, QSize(420, 310));
    QTemporaryDir cfg;
    writeWindowState(cfg.path(), saved);
    // Several starts: it must not creep either
    for (int start = 0; start < 3; ++start) {
        UiState s;
        s.load(cfg.path());
        QMainWindow w;
        s.bindMainWindow(&w);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        QTest::qWait(1000);   // past the settling, so the capture below is a real one
        QCOMPARE(w.geometry(), saved);
        s.captureMainWindow(&w);
        s.save();
        BackgroundFileWriter::instance().flush();
    }
}

void tst_UiState::mainWindowPosition_x11MinimizedStartKeepsSaved()
{
    if (QGuiApplication::platformName() != QLatin1String("xcb"))
        QSKIP("X11 only");
    const QRect a = QGuiApplication::primaryScreen()->availableGeometry();
    const QRect saved(QPoint(a.right() - 200, a.top() + 90), QSize(420, 310));
    QTemporaryDir cfg;
    writeWindowState(cfg.path(), saved);
    {   // quit without ever opening it
        UiState s;
        s.load(cfg.path());
        QMainWindow w;
        s.bindMainWindow(&w);
        w.showMinimized();
        QTest::qWait(400);
        s.captureMainWindow(&w);
        s.save();
        BackgroundFileWriter::instance().flush();
    }
    UiState s;
    s.load(cfg.path());
    QMainWindow w;
    s.bindMainWindow(&w);
    w.showMinimized();
    QTest::qWait(400);
    w.showNormal();
    QVERIFY(QTest::qWaitForWindowExposed(&w));
    QTest::qWait(400);
    QCOMPARE(w.geometry(), saved);
}

// #107: every resizable dialog reopens at the size it was left at
void tst_UiState::dialogSizes_roundTripAndClear()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QVERIFY(!s.dialogSize(QStringLiteral("FileDetailDialog")).isValid());
        s.setDialogSize(QStringLiteral("FileDetailDialog"), QSize(640, 480));
        s.setDialogSize(QStringLiteral("SearchDetailDialog"), QSize(500, 300));
        s.save();
    }
    {
        UiState r;
        r.load(cfg.path());
        QCOMPARE(r.dialogSize(QStringLiteral("FileDetailDialog")), QSize(640, 480));
        QCOMPARE(r.dialogSize(QStringLiteral("SearchDetailDialog")), QSize(500, 300));
        r.setDialogSize(QStringLiteral("SearchDetailDialog"), {});   // back to the default
        r.save();
    }
    UiState r;
    r.load(cfg.path());
    QCOMPARE(r.dialogSize(QStringLiteral("FileDetailDialog")), QSize(640, 480));
    QVERIFY(!r.dialogSize(QStringLiteral("SearchDetailDialog")).isValid());
}

// #368: every file dialog reopens in the folder it was last used in
void tst_UiState::dialogFolders_perDialog()
{
    QTemporaryDir cfg, torrents, hoster;
    const QString torrentKey = QStringLiteral("moveTorrents"), hosterKey = QStringLiteral("moveHoster");
    {
        UiState s;
        s.load(cfg.path());
        s.setDialogFolder(torrentKey, torrents.path());
        s.setDialogFolder(hosterKey, hoster.path());
        s.setDialogFolder(hosterKey, {});   // a cancelled dialog changes nothing
        s.save();
    }
    theUiState.load(cfg.path());
    QCOMPARE(FileDialogs::startDir(torrentKey, {}, QDir::homePath()), torrents.path());
    QCOMPARE(FileDialogs::startDir(hosterKey), hoster.path());
    QCOMPARE(FileDialogs::startDir(hosterKey, QDir::rootPath()), QDir::rootPath());   // the field's folder wins
    QCOMPARE(FileDialogs::startDir(QStringLiteral("never"), {}, QDir::homePath()), QDir::homePath());

    QVERIFY(hoster.remove());
    QCOMPARE(FileDialogs::startDir(hosterKey, {}, QDir::homePath()), QDir::homePath());
}

// Older builds kept one folder for all saved torrents, NZBs and link lists
void tst_UiState::dialogFolders_legacySaveDirImported()
{
    QTemporaryDir cfg;
    QFile f(cfg.filePath(QStringLiteral("uistate.yml")));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("metaFileSaveDir: /old\ndialogFolders:\n  nzbSave: /nzb\n");
    f.close();
    UiState s;
    s.load(cfg.path());
    QCOMPARE(s.dialogFolder(QStringLiteral("torrentSave")), QStringLiteral("/old"));
    QCOMPARE(s.dialogFolder(QStringLiteral("nzbSave")), QStringLiteral("/nzb"));
}

// Older builds wrote optionsWidth/optionsHeight
void tst_UiState::dialogSizes_legacyOptionsKeysImported()
{
    QTemporaryDir cfg;
    {
        QFile f(cfg.filePath(QStringLiteral("uistate.yml")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("optionsWidth: 900\noptionsHeight: 650\n");
    }
    UiState s;
    s.load(cfg.path());
    QCOMPARE(s.dialogSize(QStringLiteral("OptionsDialog")), QSize(900, 650));
}

void tst_UiState::legacyStore_importedThenRemoved()
{
    QString legacyFile;
    {
        QSettings old;
        old.setValue(QStringLiteral("search/lastMethodType"), 2);
        old.setValue(QStringLiteral("search/history"), QStringList{QStringLiteral("matrix")});
        old.setValue(QStringLiteral("transfer/topView"), 1);
        old.setValue(QStringLiteral("transfer/bottomView"), 2);
        old.sync();
        legacyFile = old.fileName();
    }
    QVERIFY(QFile::exists(legacyFile));

    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QCOMPARE(s.searchLastMethod(9), 2);
        QCOMPARE(s.searchHistory(), QStringList{QStringLiteral("matrix")});
        QCOMPARE(s.transferTopView(9), 1);
        QCOMPARE(s.transferBottomView(9), 2);
    }
    QVERIFY(QSettings().allKeys().isEmpty());
#ifdef Q_OS_LINUX
    QVERIFY(!QFile::exists(legacyFile));
#endif

    // Written to uistate.yml at once, so a second start still has it
    UiState again;
    again.load(cfg.path());
    QCOMPARE(again.searchHistory(), QStringList{QStringLiteral("matrix")});
}

void tst_UiState::legacyStore_yamlValueWins()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        s.setSearchHistory({QStringLiteral("new")});
        s.save();
    }
    {
        QSettings old;
        old.setValue(QStringLiteral("search/history"), QStringList{QStringLiteral("old")});
        old.sync();
    }
    UiState s;
    s.load(cfg.path());
    QCOMPARE(s.searchHistory(), QStringList{QStringLiteral("new")});
    QVERIFY(QSettings().allKeys().isEmpty());
}

/// A layout saved before columns were added (issue #61): the new columns must sit
/// inside the header's length, or they can't be grabbed for a drag.
void tst_UiState::headerState_newColumnsStayMovable()
{
    const auto lengthOk = [](const QHeaderView* header) {
        int total = 0;
        for (int i = 0; i < header->count(); ++i)
            total += header->sectionSize(i);
        return header->length() == total;
    };

    QStandardItemModel oldModel(1, 5);
    QTreeView oldView;
    oldView.setModel(&oldModel);
    oldView.header()->moveSection(4, 1);
    const QByteArray saved = oldView.header()->saveState();

    QStandardItemModel newModel(1, 8);
    // bindColumns() hides the default-hidden columns before the restore; that
    // is what leaves Qt's length short
    const auto hideNew = [](QHeaderView* header) {
        for (const int column : {5, 6, 7})
            header->setSectionHidden(column, true);
    };

    // Plain Qt: the bug this works around (drop the check once Qt fixes it)
    QTreeView plain;
    plain.setModel(&newModel);
    hideNew(plain.header());
    QVERIFY(plain.header()->restoreState(saved));
    const QByteArray broken = plain.header()->saveState();
    if (lengthOk(plain.header()))
        qInfo("Qt appends restored sections correctly now");
    else
        QVERIFY(!QTreeView().header()->restoreState(broken));

    QTreeView view;
    view.setModel(&newModel);
    auto* header = view.header();
    hideNew(header);
    QVERIFY(UiState::restoreHeaderState(header, saved));
    QCOMPARE(header->logicalIndex(1), 4);
    QVERIFY(lengthOk(header));
    const int last = header->sectionPosition(7) + header->sectionSize(7) / 2;
    QCOMPARE(header->logicalIndexAt(last), 7);

    // Its own state, and the one an earlier build saved, restore again
    QTreeView again;
    again.setModel(&newModel);
    QVERIFY(again.header()->restoreState(header->saveState()));
    QTreeView repaired;
    repaired.setModel(&newModel);
    hideNew(repaired.header());
    QVERIFY(UiState::restoreHeaderState(repaired.header(), broken));
    QVERIFY(lengthOk(repaired.header()));
    QCOMPARE(repaired.header()->logicalIndex(1), 4);
}

// #146: "Don't show this again" is on disk at once, even if the GUI is killed next
void tst_UiState::lowIdHintDisabled_reachesDiskWithoutExplicitSave()
{
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        QVERIFY(!s.lowIdHintDisabled());
        s.setLowIdHintDisabled(true);
        // no save(), no event loop: as if the GUI were killed right after the click
    }
    UiState r;
    r.load(cfg.path());
    QVERIFY(r.lowIdHintDisabled());
}

// #146: a second GUI window loaded before the tick must not write false back
void tst_UiState::lowIdHintDisabled_survivesStaleSecondWindow()
{
    QTemporaryDir cfg;
    UiState stale;
    stale.load(cfg.path());
    {
        UiState ticked;
        ticked.load(cfg.path());
        ticked.setLowIdHintDisabled(true);
    }
    BackgroundFileWriter::instance().flush();   // another process wrote it
    stale.save();   // its exit save
    BackgroundFileWriter::instance().flush();
    QVERIFY(stale.lowIdHintDisabled());

    UiState r;
    r.load(cfg.path());
    QVERIFY(r.lowIdHintDisabled());
}

// Open ports changed: the dismissed hint comes back, once
void tst_UiState::notePorts_bringsLowIdHintBack()
{
    using enum UiState::PortNetwork;
    QTemporaryDir cfg;
    UiState s;
    s.load(cfg.path());
    s.setLowIdHintDisabled(true);

    // never open: the user knows, no reminder
    QVERIFY(!s.notePorts(Ed2k, {}, 5662, 5672, false));
    QVERIFY(!s.notePorts(Ed2k, {}, 5700, 5672, false));
    QVERIFY(s.lowIdHintDisabled());
    QVERIFY(!s.portsNeedOpening(Ed2k));

    QVERIFY(!s.notePorts(Ed2k, {}, 5700, 5672, true));
    QVERIFY(!s.notePorts(Ed2k, {}, 5700, 5672, false));   // open once is enough
    QVERIFY(s.notePorts(Ed2k, {}, 5701, 5672, false));
    QVERIFY(!s.lowIdHintDisabled());
    QVERIFY(s.portsNeedOpening(Ed2k));
    QVERIFY(!s.portsNeedOpening(Ed3k));

    // dismissed again; the new port was never open
    s.setLowIdHintDisabled(true);
    QVERIFY(!s.notePorts(Ed2k, {}, 5702, 5672, false));
    QVERIFY(s.lowIdHintDisabled());
    QVERIFY(!s.notePorts(Ed2k, {}, 5702, 5672, true));
    QVERIFY(!s.portsNeedOpening(Ed2k));

    // UDP alone, and ed3k's port
    QVERIFY(s.notePorts(Ed2k, {}, 5702, 5673, false));
    s.setLowIdHintDisabled(true);
    QVERIFY(!s.notePorts(Ed3k, {}, 0, 5680, true));
    QVERIFY(s.notePorts(Ed3k, {}, 0, 5681, false));
    QVERIFY(!s.lowIdHintDisabled());
    QVERIFY(s.portsNeedOpening(Ed3k));
}

void tst_UiState::notePorts_whatIsNoChange()
{
    using enum UiState::PortNetwork;
    QTemporaryDir cfg;
    UiState s;
    s.load(cfg.path());
    s.setLowIdHintDisabled(true);
    QVERIFY(!s.notePorts(Ed2k, {}, 5662, 5672, true));
    QVERIFY(!s.notePorts(Ed2k, {}, 0, 0, false));        // closed
    QVERIFY(!s.notePorts(Ed2k, {}, 5662, 0, false));     // UDP not bound yet
    QVERIFY(!s.notePorts(Ed2k, {}, 5662, 5672, false));
    // another core has other ports
    QVERIFY(!s.notePorts(Ed2k, QStringLiteral("10.0.0.2"), 4662, 4672, false));
    QVERIFY(s.lowIdHintDisabled());
}

// The writer keeps another window's tick (#146), but not the one just undone
void tst_UiState::notePorts_undoneTickStaysUndone()
{
    using enum UiState::PortNetwork;
    QTemporaryDir cfg;
    {
        UiState s;
        s.load(cfg.path());
        s.setLowIdHintDisabled(true);
        s.notePorts(Ed2k, {}, 5662, 5672, true);
        s.save();
        BackgroundFileWriter::instance().flush();
    }
    {
        UiState s;   // the change is seen after a restart too
        s.load(cfg.path());
        QVERIFY(s.lowIdHintDisabled());
        QVERIFY(s.notePorts(Ed2k, {}, 5663, 5672, false));
        s.save();
        BackgroundFileWriter::instance().flush();
        s.save();
        BackgroundFileWriter::instance().flush();
        QVERIFY(!s.lowIdHintDisabled());
    }
    UiState stale;
    stale.load(cfg.path());
    QVERIFY(!stale.lowIdHintDisabled());
    QVERIFY(stale.portsNeedOpening(Ed2k));
    {
        UiState ticked;
        ticked.load(cfg.path());
        ticked.setLowIdHintDisabled(true);
    }
    BackgroundFileWriter::instance().flush();
    stale.save();   // a tick after the reset is kept as before
    BackgroundFileWriter::instance().flush();
    QVERIFY(stale.lowIdHintDisabled());
}

// The My Info column of the Server window keeps its dragged width over a restart.
void tst_UiState::serverHorzSplitter_roundTrip()
{
    struct Splitter : QSplitter {
        Splitter() : QSplitter(Qt::Horizontal)
        {
            // as in ServerPanel::setupUi
            setChildrenCollapsible(false);
            addWidget(new QWidget);
            addWidget(new QWidget);
            setStretchFactor(0, 4);
            setStretchFactor(1, 1);
        }
        using QSplitter::moveSplitter;
    };

    QTemporaryDir cfg;
    QList<int> dragged;
    {
        UiState s;
        s.load(cfg.path());
        Splitter sp;
        s.bindServerHorzSplitter(&sp);
        sp.resize(1000, 400);
        sp.show();
        const QList<int> initial = sp.sizes();
        sp.moveSplitter(600, 1);
        dragged = sp.sizes();
        QVERIFY(dragged != initial);
        s.save();
    }
    BackgroundFileWriter::instance().flush();

    UiState r;
    r.load(cfg.path());
    Splitter sp;
    r.bindServerHorzSplitter(&sp);   // before the window has its size
    sp.resize(1000, 400);
    sp.show();
    QCOMPARE(sp.sizes(), dragged);
}

QTEST_MAIN(tst_UiState)
#include "tst_UiState.moc"
