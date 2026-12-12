/// @file tst_PanelPoller.cpp
/// @brief Visibility-gated panel refresh — eMule::PanelPoller.
///
/// MainWindow keeps the panels in a QStackedWidget, so a panel on an inactive tab
/// is genuinely hidden. Nothing used to check, and every panel kept refetching its
/// whole list twice a second regardless of whether anyone could see it. The two
/// properties that matter:
///
///   - hidden means silent, and arriving at a tab shows current data rather than
///     whatever was on screen when it was last hidden;
///   - a push event pulls the next poll forward instead of opening a second
///     refetch path beside it.

#include "utils/PanelPoller.h"

#include <QElapsedTimer>
#include <QTest>
#include <QWidget>

using namespace eMule;

namespace {

constexpr int kIntervalMs = 100;

/// Long enough for several ticks, short enough to keep the suite quick.
constexpr int kSeveralTicksMs = kIntervalMs * 4;

} // namespace

class tst_PanelPoller : public QObject {
    Q_OBJECT

private slots:
    void hiddenPanel_neverRefreshes();
    void show_refreshesImmediatelyAndStartsPolling();
    void hide_stopsPolling();
    void disabled_stopsPollingEvenWhileVisible();
    void nudge_collapsesToOneRefreshPerIteration();
    void nudge_pushesTheNextTickOutAFullInterval();
    void nudge_underAStreamIsRateLimited();
    void nudge_aLongStreamSlowsDownToThePoll();
    void minimizedWindow_stopsPolling();
    void nudge_whileHiddenIsIgnored();
    void setInterval_takesEffect();
    void onScreenHook_followsTheWindowToTheTray();
};

void tst_PanelPoller::hiddenPanel_neverRefreshes()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(kIntervalMs);
    poller.setEnabled(true);

    // Enabled, but never shown: the GUI starts with five of six panels like this.
    QTest::qWait(kSeveralTicksMs);

    QVERIFY(!poller.isPolling());
    QCOMPARE(refreshes, 0);
}

void tst_PanelPoller::show_refreshesImmediatelyAndStartsPolling()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(kIntervalMs);
    poller.setEnabled(true);

    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));

    // Switching to a tab must not show data from the last time it was open.
    QCOMPARE(refreshes, 1);
    QVERIFY(poller.isPolling());

    QTest::qWait(kSeveralTicksMs);
    QVERIFY2(refreshes > 1, "polling did not continue while visible");
}

void tst_PanelPoller::hide_stopsPolling()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(kIntervalMs);
    poller.setEnabled(true);

    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    QTest::qWait(kSeveralTicksMs);
    QVERIFY(refreshes > 1);

    panel.hide();
    const int atHide = refreshes;
    QVERIFY(!poller.isPolling());

    QTest::qWait(kSeveralTicksMs);
    QCOMPARE(refreshes, atHide);
}

void tst_PanelPoller::disabled_stopsPollingEvenWhileVisible()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(kIntervalMs);
    poller.setEnabled(true);

    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    QTest::qWait(kSeveralTicksMs);

    // What a panel does when the IPC connection drops.
    poller.setEnabled(false);
    const int atDisable = refreshes;
    QVERIFY(!poller.isPolling());

    QTest::qWait(kSeveralTicksMs);
    QCOMPARE(refreshes, atDisable);
}

void tst_PanelPoller::nudge_collapsesToOneRefreshPerIteration()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(kIntervalMs);
    poller.setEnabled(true);

    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    const int afterShow = refreshes;

    // TransferPanel wires five different pushes to nudge(); several can land in the
    // same event-loop iteration.
    for (int i = 0; i < 20; ++i)
        poller.nudge();

    QCOMPARE(refreshes, afterShow);      // nothing synchronous
    QTest::qWait(20);
    QCOMPARE(refreshes, afterShow + 1);  // exactly one, not twenty
}

void tst_PanelPoller::nudge_pushesTheNextTickOutAFullInterval()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(kIntervalMs);
    poller.setEnabled(true);

    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));

    // Sit just short of a tick, then nudge. The push refresh must *replace* the
    // pending poll rather than fire beside it — that doubling is what made push
    // handlers a second refetch path.
    QTest::qWait(kIntervalMs - 30);
    const int beforeNudge = refreshes;
    poller.nudge();
    QTest::qWait(50);

    QCOMPARE(refreshes, beforeNudge + 1);
}

void tst_PanelPoller::nudge_underAStreamIsRateLimited()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(60'000);   // a panel that lives by its nudges
    poller.setEnabled(true);
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    const int afterShow = refreshes;

    // a push every 10 ms for 600 ms: the first shows at once, the last within the second
    for (int i = 0; i < 60; ++i) {
        poller.nudge();
        QTest::qWait(10);
    }
    QCOMPARE(refreshes, afterShow + 1);
    QTRY_COMPARE_WITH_TIMEOUT(refreshes, afterShow + 2, 1500);
}

void tst_PanelPoller::nudge_aLongStreamSlowsDownToThePoll()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(4000);   // a slow link, the user's choice
    poller.setEnabled(true);
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    const int afterShow = refreshes;

    // was: the whole list again each second, as long as pushes came
    QElapsedTimer stream;
    stream.start();
    while (stream.elapsed() < 6000) {
        poller.nudge();
        QTest::qWait(20);
    }
    QCOMPARE(refreshes, afterShow + 3);   // at once, after 1 s, after 2 more; then the poll (7 s)
}

void tst_PanelPoller::minimizedWindow_stopsPolling()
{
    // before the window: it takes the poller down, which calls the hook once more
    int refreshes = 0;
    QList<bool> calls;
    QWidget window;
    auto* panel = new QWidget(&window);
    PanelPoller* poller = new PanelPoller(panel, [&refreshes] { ++refreshes; });
    poller->setOnScreenHook([&calls](bool on) { calls.append(on); });
    poller->setInterval(60'000);
    poller->setEnabled(true);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QVERIFY(poller->isPolling());
    const int before = refreshes;

    window.showMinimized();
    QTRY_VERIFY(!poller->isPolling());
    QCOMPARE(calls.last(), false);
    window.showNormal();
    QTRY_VERIFY(poller->isPolling());
    QCOMPARE(calls.last(), true);
    QVERIFY(refreshes > before);   // what was missed
}

void tst_PanelPoller::nudge_whileHiddenIsIgnored()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setInterval(kIntervalMs);
    poller.setEnabled(true);

    for (int i = 0; i < 10; ++i)
        poller.nudge();
    QTest::qWait(50);

    QCOMPARE(refreshes, 0);

    // ...and the refresh on show picks up whatever those pushes were about.
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    QCOMPARE(refreshes, 1);
}

void tst_PanelPoller::setInterval_takesEffect()
{
    QWidget panel;
    int refreshes = 0;
    PanelPoller poller(&panel, [&refreshes] { ++refreshes; });
    poller.setEnabled(true);
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));

    poller.setInterval(kIntervalMs);
    QCOMPARE(poller.interval(), kIntervalMs);

    const int before = refreshes;
    QTest::qWait(kSeveralTicksMs);
    QVERIFY2(refreshes >= before + 2,
             qPrintable(QStringLiteral("expected several ticks at %1 ms, got %2")
                            .arg(kIntervalMs).arg(refreshes - before)));
}

void tst_PanelPoller::onScreenHook_followsTheWindowToTheTray()
{
    // The panel is a page inside the main window; going to the tray hides the window
    QWidget window;
    auto* panel = new QWidget(&window);
    QList<bool> calls;
    auto* poller = new PanelPoller(panel, [] {});
    poller->setOnScreenHook([&calls](bool on) { calls.append(on); });
    QVERIFY(calls.isEmpty());   // not on screen yet, nothing to release

    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QCOMPARE(calls, (QList<bool>{true}));

    window.hide();
    QCOMPARE(calls, (QList<bool>{true, false}));

    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QCOMPARE(calls, (QList<bool>{true, false, true}));

    // A poller that goes away while on screen must give its hold back
    delete poller;
    QCOMPARE(calls, (QList<bool>{true, false, true, false}));
}

QTEST_MAIN(tst_PanelPoller)
#include "tst_PanelPoller.moc"
