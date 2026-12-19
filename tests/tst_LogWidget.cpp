#include "controls/LogWidget.h"

#include <QApplication>
#include <QSignalSpy>
#include <QTabBar>
#include <QTest>

using namespace eMule;
using Ipc::LogChannel;
using Ipc::logChannelBit;

namespace {

constexpr int kAlways = logChannelBit(LogChannel::Log) | logChannelBit(LogChannel::Server);

/// Every tab shown, whatever this build and the default prefs have on.
void showAllTabs(LogWidget& w)
{
    w.setLeecherTabVisible(true);
    w.setUsenetTabVisible(true);
    w.setTorrentTabVisible(true, true);
    w.setHosterTabVisible(true, true);
    w.setEd3kTabsVisible(true, true);
}

int tabNamed(const QTabBar* bar, const QString& title)
{
    for (int i = 0; i < bar->count(); ++i)
        if (bar->tabText(i) == title)
            return i;
    return -1;
}

/// Hoster Uploads has no switch: without it in the build its lines go to Log, so are wanted
int wantedOf(const LogWidget& w) { return w.wantedChannels() & ~logChannelBit(LogChannel::HosterUpload); }

} // namespace

/// The tabs a log line lands in (LogWidget::routeEd3k): emule.ed3k by severity into ed3k /
/// ed3k Verbose, emule.ed3k.kad into ed3k Kad; with the ed3k tabs hidden, Log/Verbose.
class tst_LogWidget : public QObject {
    Q_OBJECT

private slots:
    void ed3kLinesLandInTheirTabs();
    void ed3kLinesFallBackWhenHidden();
    void ed3kDebugDroppedWithoutVerbose();
    void torrentDebugGoesToTorrentVerbose();
    void hosterDebugGoesToHosterVerbose();
    void leecherLinesLandInTheirTab();
    void leecherLinesFallBackWhenHidden();
    void onlyTheTabOnScreenIsWanted();
    void activityHighlightsTheTab();
    void lateLineSortsInAsItsOwnLine();
};

void tst_LogWidget::ed3kLinesLandInTheirTabs()
{
    LogWidget w;
    w.setEd3kTabsVisible(true, true);
    w.routeEd3k(false, QtInfoMsg, QStringLiteral("ed3k info"));
    w.routeEd3k(false, QtWarningMsg, QStringLiteral("ed3k warning"));
    w.routeEd3k(false, QtDebugMsg, QStringLiteral("ed3k debug"));
    w.routeEd3k(true, QtInfoMsg, QStringLiteral("ed3k kad info"));
    w.routeEd3k(true, QtDebugMsg, QStringLiteral("ed3k kad debug"));

    QVERIFY(w.ed3kText().contains(QStringLiteral("ed3k info")));
    QVERIFY(w.ed3kText().contains(QStringLiteral("ed3k warning")));
    QVERIFY(!w.ed3kText().contains(QStringLiteral("debug")));
    QVERIFY(!w.ed3kText().contains(QStringLiteral("kad")));
    QVERIFY(w.ed3kVerboseText().contains(QStringLiteral("ed3k debug")));
    QVERIFY(!w.ed3kVerboseText().contains(QStringLiteral("kad")));
    QVERIFY(w.ed3kKadText().contains(QStringLiteral("ed3k kad info")));
    QVERIFY(w.ed3kKadText().contains(QStringLiteral("ed3k kad debug")));
    QVERIFY(!w.logText().contains(QStringLiteral("ed3k")));
    QVERIFY(!w.verboseText().contains(QStringLiteral("ed3k")));
}

void tst_LogWidget::ed3kLinesFallBackWhenHidden()
{
    LogWidget w;
    w.setEd3kTabsVisible(false, true);
    w.routeEd3k(false, QtInfoMsg, QStringLiteral("ed3k info"));
    w.routeEd3k(false, QtWarningMsg, QStringLiteral("ed3k warning"));
    w.routeEd3k(true, QtDebugMsg, QStringLiteral("ed3k kad debug"));

    QVERIFY(w.logText().contains(QStringLiteral("ed3k info")));
    QVERIFY(w.verboseText().contains(QStringLiteral("ed3k warning")));
    // debug lines would flood Verbose: dropped
    QVERIFY(!w.verboseText().contains(QStringLiteral("kad debug")));
    QVERIFY(w.ed3kText().isEmpty() && w.ed3kKadText().isEmpty());
}

// ed3k on, ed3kVerboseLog off: debug lines go nowhere
void tst_LogWidget::ed3kDebugDroppedWithoutVerbose()
{
    LogWidget w;
    w.setEd3kTabsVisible(true, false);
    w.routeEd3k(false, QtDebugMsg, QStringLiteral("ed3k debug"));
    w.routeEd3k(false, QtInfoMsg, QStringLiteral("ed3k info"));

    QVERIFY(w.ed3kVerboseText().isEmpty());
    QVERIFY(w.ed3kText().contains(QStringLiteral("ed3k info")));
    QVERIFY(!w.verboseText().contains(QStringLiteral("ed3k")));
}

void tst_LogWidget::torrentDebugGoesToTorrentVerbose()
{
    LogWidget w;
    w.setTorrentTabVisible(true, true);
    w.routeTorrent(QtDebugMsg, QStringLiteral("bt debug"));
    w.routeTorrent(QtWarningMsg, QStringLiteral("bt warning"));
    QVERIFY(w.torrentVerboseText().contains(QStringLiteral("bt debug")));
    QVERIFY(!w.torrentText().contains(QStringLiteral("bt debug")));
    QVERIFY(w.torrentText().contains(QStringLiteral("bt warning")));

    // switch off, or BitTorrent off: dropped, never in Verbose
    w.setTorrentTabVisible(true, false);
    w.routeTorrent(QtDebugMsg, QStringLiteral("bt second"));
    w.setTorrentTabVisible(false, true);
    w.routeTorrent(QtDebugMsg, QStringLiteral("bt third"));
    QVERIFY(!w.torrentVerboseText().contains(QStringLiteral("second")));
    QVERIFY(!w.torrentVerboseText().contains(QStringLiteral("third")));
    QVERIFY(!w.verboseText().contains(QStringLiteral("bt ")));
}

void tst_LogWidget::hosterDebugGoesToHosterVerbose()
{
    LogWidget w;
    w.setHosterTabVisible(true, true);
    w.routeHoster(QtDebugMsg, QStringLiteral("hoster debug"));
    w.routeHoster(QtInfoMsg, QStringLiteral("hoster info"));
    QVERIFY(w.hosterVerboseText().contains(QStringLiteral("hoster debug")));
    QVERIFY(!w.hosterText().contains(QStringLiteral("hoster debug")));
    QVERIFY(w.hosterText().contains(QStringLiteral("hoster info")));

    w.setHosterTabVisible(false, false);
    w.routeHoster(QtDebugMsg, QStringLiteral("hoster hidden"));
    QVERIFY(!w.verboseText().contains(QStringLiteral("hoster hidden")));
}

void tst_LogWidget::leecherLinesLandInTheirTab()
{
    LogWidget w;
    w.setLeecherTabVisible(true);
    w.routeLeecher(QStringLiteral("Banned: a leecher"));

    QVERIFY(w.leecherText().contains(QStringLiteral("Banned: a leecher")));
    QVERIFY(!w.logText().contains(QStringLiteral("leecher")));
    QVERIFY(!w.verboseText().contains(QStringLiteral("leecher")));
}

// DLP off: the tab is hidden, other bans still reach Verbose
void tst_LogWidget::leecherLinesFallBackWhenHidden()
{
    LogWidget w;
    w.setLeecherTabVisible(false);
    w.routeLeecher(QStringLiteral("Banned: Userhash changed"));

    QVERIFY(w.verboseText().contains(QStringLiteral("Userhash changed")));
    QVERIFY(w.leecherText().isEmpty());
}

// The core sends only what wantedChannels() names: the main log (status bar) and the open tab
void tst_LogWidget::onlyTheTabOnScreenIsWanted()
{
    LogWidget w;
    showAllTabs(w);
    auto* bar = w.findChild<QTabBar*>();
    QVERIFY(bar);
    const int kadTab = tabNamed(bar, QStringLiteral("Kad"));
    const int ed3kKadTab = tabNamed(bar, QStringLiteral("ed3k Kad"));
    QVERIFY(kadTab >= 0 && ed3kKadTab >= 0);

    w.setOnScreen(true);
    QSignalSpy spy(&w, &LogWidget::channelsWanted);
    bar->setCurrentIndex(kadTab);
    QCOMPARE(wantedOf(w), kAlways | logChannelBit(LogChannel::Kad));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.last().at(0).toInt(), w.wantedChannels());
    bar->setCurrentIndex(ed3kKadTab);
    QCOMPARE(wantedOf(w), kAlways | logChannelBit(LogChannel::Ed3kKad));

    // Tray or another panel: the open tab's lines stop too
    w.setOnScreen(false);
    QCOMPARE(wantedOf(w), kAlways);
    QCOMPARE(spy.last().at(0).toInt(), w.wantedChannels());

    // A hidden tab's lines go to Log, so they have to come; its debug lines are dropped
    w.setTorrentTabVisible(false, true);
    QCOMPARE(wantedOf(w), kAlways | logChannelBit(LogChannel::Torrent));
}

void tst_LogWidget::activityHighlightsTheTab()
{
    LogWidget w;
    showAllTabs(w);
    auto* bar = w.findChild<QTabBar*>();
    QVERIFY(bar);
    const int kadTab = tabNamed(bar, QStringLiteral("Kad"));
    bar->setCurrentIndex(0);
    QVERIFY(bar->tabTextColor(kadTab) != QColor(Qt::red));

    w.noteActivity(logChannelBit(LogChannel::Kad));
    QCOMPARE(bar->tabTextColor(kadTab), QColor(Qt::red));
    QVERIFY(w.kadText().isEmpty());

    bar->setCurrentIndex(kadTab);
    QVERIFY(bar->tabTextColor(kadTab) != QColor(Qt::red));
}

// A line arriving after newer ones goes where its seqId says, as a line of its own: at the
// top it was glued onto the old first line, with an empty line above (bug reports 79, 97)
void tst_LogWidget::lateLineSortsInAsItsOwnLine()
{
    LogWidget w;
    w.appendLog(QStringLiteral("second"), QStringLiteral("t2"), 20);
    w.appendLog(QStringLiteral("fourth"), QStringLiteral("t4"), 40);
    w.appendLog(QStringLiteral("first"), QStringLiteral("t1"), 10);
    w.appendLog(QStringLiteral("third"), QStringLiteral("t3"), 30);
    // the widget's own "ready" line (seqId = now) sorts after these
    QVERIFY2(w.logText().startsWith(QStringLiteral("t1 first\nt2 second\nt3 third\nt4 fourth\n")), qPrintable(w.logText()));
}

QTEST_MAIN(tst_LogWidget)
#include "tst_LogWidget.moc"
