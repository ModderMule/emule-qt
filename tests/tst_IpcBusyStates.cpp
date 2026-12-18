/// @file tst_IpcBusyStates.cpp
/// @brief The GUI's IPC client against a core that is slow, silent, loading or gone.
///
/// Regression tests for a GUI that hung on a busy machine and for a start-up that
/// gave no word on why the window stayed empty. Each case builds one busy state
/// with a mock core on loopback and checks the client stays bounded and says what
/// is going on:
///   - a poll is never stacked on an unanswered one,
///   - a core that talks is not dropped for a late pong,
///   - a flood of state pushes costs a handful of handler calls,
///   - the link state names every stage of a start-up, the bad ones included,
///   - requests held during the core's load collapse to the newest,
///   - a core that will not come up is reported with the reason.

#include "TestHelpers.h"

#include "MockCore.h"

#include "DeferredRequests.h"
#include "IpcConnection.h"
#include "app/CoreStartWatch.h"
#include "app/IpcClient.h"

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QThread>
#include <QTimer>

#include <functional>
#include <memory>
#include <vector>

using namespace eMule;
using namespace eMule::Ipc;

namespace {

using Link = IpcClient::CoreLink;
using Problem = CoreStartWatch::Problem;

using testing::MockCore;

/// A loopback port nothing listens on.
quint16 closedPort()
{
    QTcpServer probe;
    if (!probe.listen(QHostAddress::LocalHost, 0))
        return 0;
    return probe.serverPort();   // freed as probe goes out of scope
}

IpcMessage statsPush(int value)
{
    IpcMessage msg(IpcMsgType::PushStatsUpdate, 0);
    QCborMap stats;
    stats.insert(QStringLiteral("value"), value);
    msg.append(stats);
    return msg;
}

IpcMessage logBatch(std::initializer_list<int> ids)
{
    QCborArray rows;
    for (const int id : ids) {
        rows.append(QCborArray{qint64(id), QStringLiteral("emule.general"),
                               qint64(QtInfoMsg), QStringLiteral("line %1").arg(id),
                               qint64(1'700'000'000)});
    }
    IpcMessage msg(IpcMsgType::PushLogBatch, 0);
    msg.append(rows);
    return msg;
}

} // namespace

class tst_IpcBusyStates : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();

    // Polling a core that is slow to answer
    void poll_isNotStackedOnAnUnansweredOne();
    void poll_asksOnceMoreWithTheNewestCallback();
    void poll_ownersDoNotShareARequest();
    void poll_isFreeAgainAfterAReconnect();
    void plainRequests_stillStack();

    // Keepalive against a core that is alive but not answering the ping
    void keepalive_coreThatTalksIsNotDropped();
    void keepalive_silentCoreIsDropped();
    void keepalive_busyLocalCoreIsWaitedForOnOneConnection();
    void keepalive_pongBehindABlockedLoopIsNotATimeout();

    // A flood from the core
    void flood_ofStatePushesReachesTheHandlerAFewTimes();
    void logBatch_isBracketedAndNeverShownTwice();
    void logs_openedTabFetchesWhatItMissed();

    // What the status bar is told
    void link_namesEveryStageOfASlowStart();
    void link_reportsACoreThatNeverAnswers();
    void link_reportsARefusedHandshake();
    void link_reportsALaunchedCoreAsStarting();
    void link_takesTheCorePidFromTheHandshake();
    void subscribe_followsTheListsOnScreen();
    void link_launchedCoreBusyLoadingIsWaitedForOnOneConnection();
    void keepalive_loadingCoreIsWaitedFor();

    // Requests held while the core loads
    void deferred_identicalReadsCollapseToTheNewest();
    void deferred_aWriteKeepsItsPlaceBeforeTheReadAfterIt();
    void deferred_differentQuestionsAreAllKept();
    void deferred_fullRefusesTheNewcomer();
    void deferred_repeatedReadDoesNotGrowWithoutBound();
    void deferred_categoriesAreAnsweredWhileLoading();
    void deferred_oneShotReadsShareTheAnswer();

    // The start-up watch
    void watch_coreThatDiedIsReportedWithoutWaitingOutTheGrace();
    void watch_coreThatAcceptsButNeverAnswers();
    void watch_nothingListening();
    void watch_refusalIsReportedAtOnce();
    void watch_clearsWhenTheCoreAnswers();
};

void tst_IpcBusyStates::initTestCase()
{
    qRegisterMetaType<IpcMessage>();
    qRegisterMetaType<CoreStartWatch::Problem>();
}

// ---------------------------------------------------------------------------
// Polling
// ---------------------------------------------------------------------------

void tst_IpcBusyStates::poll_isNotStackedOnAnUnansweredOne()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerRequests = false;   // busy: it reads the request and says nothing

    IpcClient client;
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);

    // A panel's 500 ms timer over a core that takes a minute: 120 ticks
    int replies = 0;
    for (int tick = 0; tick < 120; ++tick) {
        client.sendPoll(this, IpcMessage(IpcMsgType::GetDownloads),
                        [&replies](const IpcMessage&) { ++replies; });
        QCoreApplication::processEvents();
    }
    QTest::qWait(100);

    // One question on the wire, not 120 — and so one list to apply, not 120
    QCOMPARE(core.count(IpcMsgType::GetDownloads), 1);
    QCOMPARE(client.pollsSkipped(), quint64(119));
    QCOMPARE(replies, 0);
}

void tst_IpcBusyStates::poll_asksOnceMoreWithTheNewestCallback()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerRequests = false;

    IpcClient client;
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);

    QList<int> ran;
    for (int tick = 1; tick <= 5; ++tick) {
        client.sendPoll(this, IpcMessage(IpcMsgType::GetDownloads),
                        [&ran, tick](const IpcMessage&) { ran.append(tick); });
    }
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::GetDownloads), 1, 3000);

    // The core gets round to it. The reply belongs to the first tick; what was
    // asked meanwhile is worth exactly one fresh request, not four.
    core.reply(core.last(IpcMsgType::GetDownloads));
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::GetDownloads), 2, 3000);
    QCOMPARE(ran, (QList<int>{1}));

    core.reply(core.last(IpcMsgType::GetDownloads));
    QTRY_COMPARE_WITH_TIMEOUT(ran, (QList<int>{1, 5}), 3000);

    // Nobody asked since: the line goes quiet
    QTest::qWait(100);
    QCOMPARE(core.count(IpcMsgType::GetDownloads), 2);
}

void tst_IpcBusyStates::poll_ownersDoNotShareARequest()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerRequests = false;

    IpcClient client;
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);

    // The status bar and the Statistics page both poll GetStats, for different
    // widgets. Sharing one request would starve whichever asks second.
    QObject statusBar, statsPage;
    int forStatusBar = 0, forStatsPage = 0;
    for (int tick = 0; tick < 10; ++tick) {
        client.sendPoll(&statusBar, IpcMessage(IpcMsgType::GetStats),
                        [&forStatusBar](const IpcMessage&) { ++forStatusBar; });
        client.sendPoll(&statsPage, IpcMessage(IpcMsgType::GetStats),
                        [&forStatsPage](const IpcMessage&) { ++forStatsPage; });
    }
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::GetStats), 2, 3000);

    // A different question from the same owner is its own request too
    IpcMessage history(IpcMsgType::GetSpeedHistory);
    history.append(qint64(7));
    client.sendPoll(&statusBar, history, {});
    history = IpcMessage(IpcMsgType::GetSpeedHistory);
    history.append(qint64(8));
    client.sendPoll(&statusBar, history, {});
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::GetSpeedHistory), 2, 3000);

    for (const IpcMessage& msg : std::as_const(core.received)) {
        if (msg.type() == IpcMsgType::GetStats)
            core.reply(msg);
    }
    QTRY_VERIFY_WITH_TIMEOUT(forStatusBar >= 1 && forStatsPage >= 1, 3000);
}

void tst_IpcBusyStates::poll_isFreeAgainAfterAReconnect()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerRequests = false;

    IpcClient client;
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);

    QList<bool> outcomes;
    client.sendPoll(this, IpcMessage(IpcMsgType::GetUploads),
                    [&outcomes](const IpcMessage& reply) { outcomes.append(reply.isValid()); });
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::GetUploads), 1, 3000);

    // The core falls over with the poll unanswered. Its callback fails — and the
    // slot must not stay taken, or that list would never refresh again.
    core.dropClient();
    QTRY_VERIFY_WITH_TIMEOUT(!client.isConnected(), 3000);
    QTRY_COMPARE_WITH_TIMEOUT(outcomes, (QList<bool>{false}), 3000);

    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 5000);
    client.sendPoll(this, IpcMessage(IpcMsgType::GetUploads), {});
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::GetUploads), 2, 3000);
}

void tst_IpcBusyStates::plainRequests_stillStack()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerRequests = false;

    IpcClient client;
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);

    // The control for the tests above, and the contract for everything that is
    // not a poll: a user action is sent every time it is asked for.
    for (int i = 0; i < 5; ++i)
        client.sendRequest(IpcMessage(IpcMsgType::GetDownloads));
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::GetDownloads), 5, 3000);
}

// ---------------------------------------------------------------------------
// Keepalive
// ---------------------------------------------------------------------------

void tst_IpcBusyStates::keepalive_coreThatTalksIsNotDropped()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerPing = false;   // too busy for the ping…

    IpcClient client;
    client.setTimeouts(2000, 200, 100);   // ping every 200 ms, 100 ms for the pong
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QSignalSpy lostSpy(&client, &IpcClient::disconnected);

    // …but pushing state the whole time. A reconnect here refetched every list
    // from a core that was already behind.
    QTimer pusher;
    int value = 0;
    connect(&pusher, &QTimer::timeout, &core, [&] { core.push(statsPush(++value)); });
    pusher.start(40);

    QTest::qWait(1000);   // five keepalive windows
    QVERIFY(core.count(IpcMsgType::Ping) >= 3);
    QCOMPARE(lostSpy.count(), 0);
    QVERIFY(client.isConnected());
    QCOMPARE(client.coreLink(), Link::Ready);
}

void tst_IpcBusyStates::keepalive_silentCoreIsDropped()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerPing = false;

    IpcClient client;
    client.setTimeouts(2000, 200, 100);   // ping every 200 ms, 100 ms for the pong
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QSignalSpy lostSpy(&client, &IpcClient::disconnected);

    // The control: not a byte from the core, so the keepalive still does its job
    // (after the bounded wait for a busy local core)
    QTRY_COMPARE_WITH_TIMEOUT(lostSpy.count(), 1, 3000);
    QCOMPARE(client.coreLink(), Link::NotResponding);
}

void tst_IpcBusyStates::keepalive_busyLocalCoreIsWaitedForOnOneConnection()
{
    // #200: a local core whose loop is held for a while past the pong window.
    // Reconnecting queued new connections behind the same work and refetched
    // every list once it came back.
    MockCore core;
    QVERIFY(core.listen());

    IpcClient client;
    client.setTimeouts(2000, 200, 300);   // ping every 200 ms, 300 ms for the pong
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QSignalSpy lostSpy(&client, &IpcClient::disconnected);

    core.answerPing = false;   // silent: no pong, no push
    QTest::qWait(1000);        // well past the pong window, inside the wait
    QCOMPARE(lostSpy.count(), 0);
    QCOMPARE(core.connections, 1);

    // The core comes back on the same connection
    core.push(statsPush(1));
    core.answerPing = true;
    QTest::qWait(1500);
    QCOMPARE(lostSpy.count(), 0);
    QCOMPARE(core.connections, 1);
    QVERIFY(client.isConnected());
    QCOMPARE(client.coreLink(), Link::Ready);
}

void tst_IpcBusyStates::keepalive_pongBehindABlockedLoopIsNotATimeout()
{
    MockCore core;
    QVERIFY(core.listen());

    IpcClient client;
    client.setTimeouts(2000, 200, 100);   // ping every 200 ms, 100 ms for the pong
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QSignalSpy lostSpy(&client, &IpcClient::disconnected);

    // The core answers the ping at once, then this thread — the GUI's — is held
    // for longer than the pong window, as by a slow paint or a disk stall. When
    // it comes back the timeout and the pong are both due; the pong must win.
    int stalls = 0;
    core.answerPing = false;
    core.onRequest = {};
    QTimer watch;
    connect(&watch, &QTimer::timeout, &core, [&] {
        if (stalls == 0 && core.count(IpcMsgType::Ping) >= 1) {
            ++stalls;
            core.reply(core.last(IpcMsgType::Ping));
            QCoreApplication::sendPostedEvents();
            QThread::msleep(400);
            core.answerPing = true;
        }
    });
    watch.start(5);

    QTRY_COMPARE_WITH_TIMEOUT(stalls, 1, 3000);
    QTest::qWait(400);
    QCOMPARE(lostSpy.count(), 0);
    QVERIFY(client.isConnected());
}

// ---------------------------------------------------------------------------
// Floods
// ---------------------------------------------------------------------------

void tst_IpcBusyStates::flood_ofStatePushesReachesTheHandlerAFewTimes()
{
    MockCore core;
    QVERIFY(core.listen());

    IpcClient client;
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);

    // A handler that costs what refreshing a panel costs
    QList<qint64> statsSeen;
    int downloadNudges = 0, notices = 0;
    connect(&client, &IpcClient::statsUpdated, this, [&](const IpcMessage& msg) {
        statsSeen.append(msg.fieldMap(0).value(QStringLiteral("value")).toInteger());
        QThread::msleep(2);
    });
    connect(&client, &IpcClient::downloadUpdated, this, [&] { ++downloadNudges; });
    connect(&client, &IpcClient::notifierEvent, this, [&] { ++notices; });

    // Minutes of backlog arriving in one go: 3000 state pushes of two kinds, and
    // a few events that each have to get through.
    constexpr int kPushes = 1500;
    for (int i = 1; i <= kPushes; ++i) {
        core.push(statsPush(i));
        core.push(IpcMessage(IpcMsgType::PushDownloadUpdate, 0));
        if (i % 500 == 0)
            core.push(IpcMessage(IpcMsgType::PushNotifierEvent, 0));
    }

    QElapsedTimer clock;
    clock.start();
    QTRY_VERIFY_WITH_TIMEOUT(!statsSeen.isEmpty() && statsSeen.last() == kPushes, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(notices, 3, 3000);

    // Handled one by one this is 3 s of handler time. Only the newest of each
    // kind is worth handling, and the last state shown is the last one sent.
    QVERIFY2(statsSeen.size() < kPushes / 10, qPrintable(QString::number(statsSeen.size())));
    QVERIFY2(downloadNudges < kPushes / 10, qPrintable(QString::number(downloadNudges)));
    QVERIFY2(clock.elapsed() < 2000, qPrintable(QString::number(clock.elapsed())));
}

void tst_IpcBusyStates::logBatch_isBracketedAndNeverShownTwice()
{
    MockCore core;
    QVERIFY(core.listen());

    IpcClient client;
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QTest::qWait(600);   // the connect-time SyncLogs has come and gone

    QSignalSpy startSpy(&client, &IpcClient::logBatchStarted);
    QSignalSpy lineSpy(&client, &IpcClient::logMessageReceived);
    QSignalSpy endSpy(&client, &IpcClient::logBatchFinished);

    core.push(logBatch({1, 2, 3}));
    QTRY_COMPARE_WITH_TIMEOUT(endSpy.count(), 1, 3000);
    QCOMPARE(startSpy.count(), 1);
    QCOMPARE(lineSpy.count(), 3);
    // The shape main.cpp's log handler reads
    const auto line = lineSpy.at(2).at(0).value<IpcMessage>();
    QCOMPARE(line.type(), IpcMsgType::PushLogMessage);
    QCOMPARE(line.fieldInt(0), qint64(3));
    QCOMPARE(line.fieldString(3), QStringLiteral("line 3"));

    // A batch overlapping what is on screen adds only its new lines
    core.push(logBatch({2, 3, 4}));
    QTRY_COMPARE_WITH_TIMEOUT(endSpy.count(), 2, 3000);
    QCOMPARE(lineSpy.count(), 4);
}

void tst_IpcBusyStates::logs_openedTabFetchesWhatItMissed()
{
    constexpr int kLog = logChannelBit(LogChannel::Log);
    constexpr int kKad = logChannelBit(LogChannel::Kad);
    const auto row = [](int id, const char* cat) {
        return QCborArray{qint64(id), QString::fromLatin1(cat), qint64(QtInfoMsg),
                          QStringLiteral("line %1").arg(id), qint64(1'700'000'000)};
    };
    const auto batch = [](const QCborArray& line) {
        QCborArray rows;   // not {line}: that copies the line instead of nesting it
        rows.append(line);
        IpcMessage msg(IpcMsgType::PushLogBatch, 0);
        msg.append(rows);
        return msg;
    };

    MockCore core;
    QVERIFY(core.listen());
    core.syncLogs = [&](const IpcMessage& msg) {
        // Lines 1 (main log), 2 and 3 (Kad) are buffered
        QCborArray rows;
        if (msg.fieldInt(1) & kLog)
            rows.append(row(1, "emule.general"));
        if (msg.fieldInt(1) & kKad) {
            rows.append(row(2, "emule.kad"));
            rows.append(row(3, "emule.kad"));
        }
        QCborArray newest;
        for (int c = 0; c < kLogChannelCount; ++c)
            newest.append(qint64(c == int(LogChannel::Log) ? 1 : c == int(LogChannel::Kad) ? 3 : 0));
        IpcMessage reply = IpcMessage::makeResult(msg.seqId(), true, rows);
        reply.append(newest);
        return reply;
    };

    IpcClient client;
    QSignalSpy lines(&client, &IpcClient::logMessageReceived);
    QSignalSpy activity(&client, &IpcClient::logActivity);
    client.followLogChannels(kLog);
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    // Pushed before the first sync: dropped, or it would hide the older lines
    core.push(batch(row(1, "emule.general")));

    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::SyncLogs), 1, 3000);
    QCOMPARE(core.last(IpcMsgType::SyncLogs).fieldInt(1), int64_t(kLog));
    QCOMPARE(core.last(IpcMsgType::SyncLogs).fieldInt(2), int64_t(kLog));
    QTRY_COMPARE_WITH_TIMEOUT(activity.count(), 1, 3000);   // Kad holds lines nobody saw
    QCOMPARE(activity.at(0).at(0).toInt(), kKad);
    QCOMPARE(lines.count(), 1);

    // Kad tab opened: only its lines are asked for, and followed from now on
    client.followLogChannels(kLog | kKad);
    QTRY_COMPARE_WITH_TIMEOUT(lines.count(), 3, 3000);
    const IpcMessage opened = core.last(IpcMsgType::SyncLogs);
    QCOMPARE(opened.fieldInt(0), int64_t(0));
    QCOMPARE(opened.fieldInt(1), int64_t(kKad));
    QCOMPARE(opened.fieldInt(2), int64_t(kLog | kKad));
    QCOMPARE(activity.count(), 1);

    // Left again: nothing fetched, and nothing new to tell
    client.followLogChannels(kLog);
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::SyncLogs), 3, 3000);
    QCOMPARE(core.last(IpcMsgType::SyncLogs).fieldInt(1), int64_t(0));
    QCOMPARE(core.last(IpcMsgType::SyncLogs).fieldInt(2), int64_t(kLog));

    // Opened once more: asked from its own last line, shown ones are not repeated
    client.followLogChannels(kLog | kKad);
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::SyncLogs), 4, 3000);
    QCOMPARE(core.last(IpcMsgType::SyncLogs).fieldInt(0), int64_t(3));
    core.push(batch(row(4, "emule.kad")));
    QTRY_COMPARE_WITH_TIMEOUT(lines.count(), 4, 3000);
    QCOMPARE(lines.last().at(0).value<IpcMessage>().fieldInt(0), int64_t(4));
    QCOMPARE(activity.count(), 1);
}

// ---------------------------------------------------------------------------
// Link state
// ---------------------------------------------------------------------------

void tst_IpcBusyStates::link_namesEveryStageOfASlowStart()
{
    MockCore core;
    QVERIFY(core.listen());
    core.loading = true;
    core.loadStage = QStringLiteral("known-files");

    IpcClient client;
    QList<Link> seen;
    connect(&client, &IpcClient::coreLinkChanged, this, [&] {
        if (seen.isEmpty() || seen.last() != client.coreLink())
            seen.append(client.coreLink());
    });
    QCOMPARE(client.coreLink(), Link::Offline);

    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);

    // Connected, and the lists are held: the GUI must be able to say so
    QCOMPARE(seen, (QList<Link>{Link::Connecting, Link::Handshaking, Link::Loading}));
    QVERIFY(client.coreLoading());
    QCOMPARE(client.loadStage(), QStringLiteral("known-files"));

    // The load moves on: same state, new stage, and the GUI is told
    QSignalSpy changeSpy(&client, &IpcClient::coreLinkChanged);
    IpcMessage stage(IpcMsgType::PushCoreLoading, 0);
    stage.append(true);
    stage.append(QStringLiteral("part-files"));
    core.push(stage);
    QTRY_COMPARE_WITH_TIMEOUT(client.loadStage(), QStringLiteral("part-files"), 3000);
    QCOMPARE(changeSpy.count(), 1);
    QCOMPARE(client.coreLink(), Link::Loading);

    IpcMessage done(IpcMsgType::PushCoreLoading, 0);
    done.append(false);
    done.append(QString());
    core.push(done);
    QTRY_COMPARE_WITH_TIMEOUT(client.coreLink(), Link::Ready, 3000);
    QVERIFY(!client.coreLoading());
    QVERIFY(client.loadStage().isEmpty());

    client.disconnectFromDaemon();
    QCOMPARE(client.coreLink(), Link::Offline);
}

void tst_IpcBusyStates::link_reportsACoreThatNeverAnswers()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerHandshake = false;   // accepts the connection, then nothing

    IpcClient client;
    client.setTimeouts(200, 30'000, 10'000);
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());

    QTRY_COMPARE_WITH_TIMEOUT(client.coreLink(), Link::Handshaking, 3000);
    QTRY_COMPARE_WITH_TIMEOUT(client.coreLink(), Link::NotResponding, 3000);
    QVERIFY(!client.isConnected());

    // It keeps trying, and the retry in between does not paper over the state:
    // "Connecting…" every second would read as progress.
    QList<Link> during;
    connect(&client, &IpcClient::coreLinkChanged, this, [&] { during.append(client.coreLink()); });
    QTRY_VERIFY_WITH_TIMEOUT(core.connections >= 3, 8000);
    QVERIFY(client.connectAttempts() >= 3);
    for (const Link link : std::as_const(during))
        QCOMPARE(link, Link::NotResponding);

    // The core finally answers: straight to Ready, count reset
    core.answerHandshake = true;
    QTRY_COMPARE_WITH_TIMEOUT(client.coreLink(), Link::Ready, 8000);
    QCOMPARE(client.connectAttempts(), 0);
}

void tst_IpcBusyStates::link_reportsARefusedHandshake()
{
    MockCore core;
    QVERIFY(core.listen());
    core.refuseWith = QStringLiteral("Invalid token");

    IpcClient client;
    client.setTimeouts(300, 30'000, 10'000);
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());

    // Used to surface only as "handshake timed out", ten seconds later
    QTRY_COMPARE_WITH_TIMEOUT(client.coreLink(), Link::Refused, 3000);
    QCOMPARE(client.refusalText(), QStringLiteral("Invalid token"));
    QVERIFY(!client.isConnected());

    // The timeout that follows does not replace the reason with a vaguer one
    QTest::qWait(500);
    QCOMPARE(client.coreLink(), Link::Refused);
}

void tst_IpcBusyStates::link_reportsALaunchedCoreAsStarting()
{
    const quint16 port = closedPort();
    QVERIFY(port != 0);

    IpcClient client;
    client.expectDaemonStart();
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), port);
    QCOMPARE(client.coreLink(), Link::Starting);

    // Nothing listens yet; it retries quickly and keeps saying "starting"
    // (a refused connect to loopback takes Windows seconds, not milliseconds)
    QTRY_VERIFY_WITH_TIMEOUT(client.connectAttempts() >= 3, 15'000);
    QCOMPARE(client.coreLink(), Link::Starting);
    QVERIFY(!client.isConnected());
}

void tst_IpcBusyStates::link_launchedCoreBusyLoadingIsWaitedForOnOneConnection()
{
    // Issues #24/#40: a core we launched accepts, then a load stage holds its loop
    // past the handshake timeout. Reconnecting showed "not responding (attempt N)"
    // and queued the new connection behind the same stage.
    MockCore core;
    QVERIFY(core.listen());
    core.answerHandshake = false;

    IpcClient client;
    client.setTimeouts(150, 30'000, 10'000);
    client.expectDaemonStart();
    QList<Link> seen;
    connect(&client, &IpcClient::coreLinkChanged, this, [&] {
        if (seen.isEmpty() || seen.last() != client.coreLink())
            seen.append(client.coreLink());
    });
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());

    QTRY_COMPARE_WITH_TIMEOUT(client.coreLink(), Link::Handshaking, 3000);
    QTest::qWait(700);   // several handshake timeouts
    QCOMPARE(core.connections, 1);
    QCOMPARE(client.coreLink(), Link::Handshaking);

    // The stage ends: the first handshake is answered on the first connection
    core.answerHandshake = true;
    const IpcMessage hello = core.last(IpcMsgType::Handshake);
    IpcMessage ok(IpcMsgType::HandshakeOk, hello.seqId());
    ok.append(QStringLiteral("1.0"));
    ok.append(QStringLiteral("mock core"));
    ok.append(QStringLiteral("session-1"));
    ok.append(false);
    ok.append(QString());
    core.push(ok);
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QCOMPARE(core.connections, 1);
    QVERIFY(!seen.contains(Link::NotResponding));
}

void tst_IpcBusyStates::keepalive_loadingCoreIsWaitedFor()
{
    MockCore core;
    QVERIFY(core.listen());
    core.loading = true;
    core.loadStage = QStringLiteral("shared-files");

    IpcClient client;
    client.setTimeouts(2000, 200, 100);   // ping every 200 ms, 100 ms for the pong
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QSignalSpy lostSpy(&client, &IpcClient::disconnected);

    // A load stage holds the core's loop: no pong, no push
    core.answerPing = false;
    QTest::qWait(1000);
    QCOMPARE(lostSpy.count(), 0);
    QCOMPARE(client.coreLink(), Link::Loading);

    // Loaded: from now on a silent core is dropped as before
    IpcMessage done(IpcMsgType::PushCoreLoading, 0);
    done.append(false);
    done.append(QString());
    core.push(done);
    QTRY_COMPARE_WITH_TIMEOUT(client.coreLink(), Link::Ready, 3000);
    QTRY_COMPARE_WITH_TIMEOUT(lostSpy.count(), 1, 2000);
}

// ---------------------------------------------------------------------------
// Deferred requests
// ---------------------------------------------------------------------------

void tst_IpcBusyStates::link_takesTheCorePidFromTheHandshake()
{
    // A core restarted on Windows is a new process: the GUI must learn its pid
    MockCore core;
    QVERIFY(core.listen());
    core.pid = 4242;
    IpcClient client;
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QCOMPARE(client.corePid(), qint64(4242));
    client.disconnectFromDaemon();

    // An older core sends none: unknown, never a stale or bogus number
    MockCore older;
    QVERIFY(older.listen());
    IpcClient client2;
    client2.connectToDaemon(QHostAddress(QHostAddress::LocalHost), older.port());
    QTRY_VERIFY_WITH_TIMEOUT(client2.isConnected(), 3000);
    QCOMPARE(client2.corePid(), qint64(0));
    client2.disconnectFromDaemon();
}

void tst_IpcBusyStates::subscribe_followsTheListsOnScreen()
{
    MockCore core;
    QVERIFY(core.listen());
    IpcClient client;
    auto mask = [&core] { return core.last(IpcMsgType::Subscribe).fieldInt(0); };

    // No list has taken part yet: everything, as before
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::Subscribe), 1, 3000);
    QCOMPARE(mask(), qint64(PushGroupAll));

    // Transfers on screen, then a tab switch to Torrents
    const auto transfers = client.pushGroupHold(PushGroupTransfers);
    const auto torrents = client.pushGroupHold(PushGroupTorrents);
    transfers(true);
    QTRY_COMPARE_WITH_TIMEOUT(mask(), qint64(PushGroupTransfers), 3000);
    torrents(true);
    transfers(false);
    QTRY_COMPARE_WITH_TIMEOUT(mask(), qint64(PushGroupTorrents), 3000);

    // To the tray: only the pushes outside every group are left
    torrents(false);
    QTRY_COMPARE_WITH_TIMEOUT(mask(), qint64(0), 3000);
    const int sent = core.count(IpcMsgType::Subscribe);
    torrents(false);   // no change, nothing sent; the count never goes below 0
    torrents(true);
    QTRY_COMPARE_WITH_TIMEOUT(mask(), qint64(PushGroupTorrents), 3000);
    QCOMPARE(core.count(IpcMsgType::Subscribe), sent + 1);

    // A reconnect hands the new link the current mask, not "everything"
    core.dropClient();
    QTRY_COMPARE_WITH_TIMEOUT(core.connections, 2, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 3000);
    QTRY_COMPARE_WITH_TIMEOUT(core.count(IpcMsgType::Subscribe), sent + 2, 3000);
    QCOMPARE(mask(), qint64(PushGroupTorrents));
    client.disconnectFromDaemon();
}

void tst_IpcBusyStates::deferred_identicalReadsCollapseToTheNewest()
{
    DeferredRequests held;

    // A client polling GetDownloads twice a second through a one-minute load
    QList<int> refused;
    for (int seq = 1; seq <= 120; ++seq) {
        if (const auto old = held.hold(IpcMessage(IpcMsgType::GetDownloads, seq)))
            refused.append(old->seqId());
    }

    // One list to build instead of 120: the newest runs, the last kMaxSharers older
    // ones share its answer, the rest were refused oldest first
    const int sharers = DeferredRequests::kMaxSharers;
    QCOMPARE(refused.size(), 119 - sharers);
    QCOMPARE(refused.first(), 1);
    QCOMPARE(refused.last(), 119 - sharers);
    QCOMPARE(held.size(), 1);

    const auto replay = held.take();
    QCOMPARE(static_cast<int>(replay.size()), 1);
    QCOMPARE(replay.front().msg.seqId(), 120);
    QCOMPARE(static_cast<int>(replay.front().alsoAnswers.size()), sharers);
    QCOMPARE(replay.front().alsoAnswers.front(), 120 - sharers);
    QCOMPARE(replay.front().alsoAnswers.back(), 119);
    QCOMPARE(held.size(), 0);
    QVERIFY(held.take().empty());
}

void tst_IpcBusyStates::deferred_oneShotReadsShareTheAnswer()
{
    // Report 26: four panels ask the same thing once at connect. None may be refused,
    // a one-shot caller never asks again.
    DeferredRequests held;
    for (int seq = 1; seq <= 4; ++seq)
        QVERIFY(!held.hold(IpcMessage(IpcMsgType::GetSharedFiles, seq)));

    const auto replay = held.take();
    QCOMPARE(static_cast<int>(replay.size()), 1);
    QCOMPARE(replay.front().msg.seqId(), 4);
    QCOMPARE(replay.front().alsoAnswers, (std::vector<int>{1, 2, 3}));

    // The copy is the same answer under the older seqId
    IpcMessage reply = IpcMessage::makeResult(4, true, QCborValue(QStringLiteral("list")));
    const IpcMessage copy = reply.withSeqId(2);
    QCOMPARE(copy.seqId(), 2);
    QCOMPARE(copy.type(), reply.type());
    QCOMPARE(copy.field(1), reply.field(1));
    QCOMPARE(reply.seqId(), 4);
}

void tst_IpcBusyStates::deferred_categoriesAreAnsweredWhileLoading()
{
    // Report 26: Transfers, Usenet, Search and Shared Files each ask once at connect.
    // Held, all but the newest were refused and never asked again.
    QVERIFY(answeredWhileLoading(IpcMsgType::GetCategories));
    QVERIFY(answeredWhileLoading(IpcMsgType::GetPreferences));
    // lists still being read do wait
    QVERIFY(!answeredWhileLoading(IpcMsgType::GetDownloads));
    QVERIFY(!answeredWhileLoading(IpcMsgType::GetSharedFiles));
}

void tst_IpcBusyStates::deferred_aWriteKeepsItsPlaceBeforeTheReadAfterIt()
{
    DeferredRequests held;

    IpcMessage pause(IpcMsgType::PauseDownload, 2);
    pause.append(QStringLiteral("0123456789ABCDEF0123456789ABCDEF"));

    QVERIFY(!held.hold(IpcMessage(IpcMsgType::GetDownloads, 1)));
    QVERIFY(!held.hold(pause));
    QVERIFY(!held.hold(IpcMessage(IpcMsgType::GetDownloads, 3)));

    // The surviving read comes after the pause, so its answer shows the pause;
    // the older read gets that answer too
    const auto replay = held.take();
    QCOMPARE(static_cast<int>(replay.size()), 2);
    QCOMPARE(replay[0].msg.type(), IpcMsgType::PauseDownload);
    QCOMPARE(replay[1].msg.seqId(), 3);
    QCOMPARE(replay[1].alsoAnswers, (std::vector<int>{1}));

    // A write is never dropped for looking like another
    QVERIFY(!held.hold(pause));
    QVERIFY(!held.hold(pause));
    QCOMPARE(held.size(), 2);
}

void tst_IpcBusyStates::deferred_differentQuestionsAreAllKept()
{
    DeferredRequests held;

    IpcMessage a(IpcMsgType::GetDownloadSources, 1);
    a.append(QStringLiteral("AAAA"));
    IpcMessage b(IpcMsgType::GetDownloadSources, 2);
    b.append(QStringLiteral("BBBB"));

    QVERIFY(!held.hold(a));
    QVERIFY(!held.hold(b));
    QVERIFY(!held.hold(IpcMessage(IpcMsgType::GetUploads, 3)));
    QCOMPARE(held.size(), 3);
}

void tst_IpcBusyStates::deferred_fullRefusesTheNewcomer()
{
    DeferredRequests held;

    for (int seq = 1; seq <= DeferredRequests::kMaxHeld; ++seq) {
        IpcMessage msg(IpcMsgType::PauseDownload, seq);
        QVERIFY(!held.hold(msg));
    }
    QCOMPARE(held.size(), DeferredRequests::kMaxHeld);

    // Past the cap nothing more is kept: the daemon's memory is not the queue
    const auto refused = held.hold(IpcMessage(IpcMsgType::PauseDownload, 99'999));
    QVERIFY(refused);
    QCOMPARE(refused->seqId(), 99'999);
    const auto refusedRead = held.hold(IpcMessage(IpcMsgType::GetDownloads, 100'000));
    QVERIFY(refusedRead);
    QCOMPARE(refusedRead->seqId(), 100'000);
    QCOMPARE(held.size(), DeferredRequests::kMaxHeld);
}

void tst_IpcBusyStates::deferred_repeatedReadDoesNotGrowWithoutBound()
{
    DeferredRequests held;
    QVERIFY(!held.hold(IpcMessage(IpcMsgType::PauseDownload, 1)));

    // A client asking the same thing over and over through a long load
    const int rounds = DeferredRequests::kMaxHeld * 5;
    for (int seq = 2; seq < 2 + rounds; ++seq) {
        const auto refused = held.hold(IpcMessage(IpcMsgType::GetDownloads, seq));
        QCOMPARE(refused.has_value(), seq > 2 + DeferredRequests::kMaxSharers);
        if (refused)
            QCOMPARE(refused->seqId(), seq - 1 - DeferredRequests::kMaxSharers);
        QVERIFY(held.slotCount() <= DeferredRequests::kMaxHeld * 2);
    }
    QCOMPARE(held.size(), 2);

    // Still the write first, then the newest read
    const auto replay = held.take();
    QCOMPARE(replay.size(), std::size_t(2));
    QCOMPARE(replay[0].msg.type(), IpcMsgType::PauseDownload);
    QCOMPARE(replay[1].msg.seqId(), 1 + rounds);
    QCOMPARE(static_cast<int>(replay[1].alsoAnswers.size()), DeferredRequests::kMaxSharers);
}

// ---------------------------------------------------------------------------
// Start-up watch
// ---------------------------------------------------------------------------

void tst_IpcBusyStates::watch_coreThatDiedIsReportedWithoutWaitingOutTheGrace()
{
    const quint16 port = closedPort();
    QVERIFY(port != 0);

    IpcClient client;
    CoreStartWatch watch(&client);
    watch.setCheckIntervalMs(20);
    watch.setGraceMs(60'000);   // would be a minute of silence
    bool alive = true;
    watch.setProbes({[&alive] { return alive; }, [] { return true; }});
    QSignalSpy spy(&watch, &CoreStartWatch::problemChanged);

    client.expectDaemonStart();
    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), port);
    watch.restart();

    // Still starting: patience
    QTest::qWait(200);
    QCOMPARE(watch.problem(), Problem::None);
    QCOMPARE(spy.count(), 0);

    // The launched process is gone. No port will ever open.
    alive = false;
    QTRY_COMPARE_WITH_TIMEOUT(watch.problem(), Problem::CoreExited, 2000);
    QCOMPARE(spy.count(), 1);

    // Retry: the question is open again
    alive = true;
    watch.restart();
    QCOMPARE(watch.problem(), Problem::None);
}

void tst_IpcBusyStates::watch_coreThatAcceptsButNeverAnswers()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerHandshake = false;

    IpcClient client;
    client.setTimeouts(150, 30'000, 10'000);
    CoreStartWatch watch(&client);
    watch.setCheckIntervalMs(20);
    watch.setGraceMs(400);
    int portProbes = 0;
    watch.setProbes({{}, [&portProbes] { ++portProbes; return false; }});

    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    watch.restart();

    QTest::qWait(200);
    QCOMPARE(watch.problem(), Problem::None);   // inside the grace

    QTRY_COMPARE_WITH_TIMEOUT(watch.problem(), Problem::NoAnswer, 3000);

    // Judged once. The port probe binds the port; repeated every second it could
    // take it from a core that is at that moment trying to open it.
    QTest::qWait(200);
    QVERIFY2(portProbes <= 1, qPrintable(QString::number(portProbes)));
}

void tst_IpcBusyStates::watch_nothingListening()
{
    const quint16 port = closedPort();
    QVERIFY(port != 0);

    IpcClient client;
    CoreStartWatch watch(&client);
    watch.setCheckIntervalMs(20);
    watch.setGraceMs(300);
    watch.setProbes({{}, [] { return true; }});

    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), port);
    watch.restart();
    QTRY_COMPARE_WITH_TIMEOUT(watch.problem(), Problem::Unreachable, 3000);

    // Not trying is not a problem: nothing is overdue once the user disconnects
    client.disconnectFromDaemon();
    watch.restart();
    QTest::qWait(500);
    QCOMPARE(watch.problem(), Problem::None);
}

void tst_IpcBusyStates::watch_refusalIsReportedAtOnce()
{
    MockCore core;
    QVERIFY(core.listen());
    core.refuseWith = QStringLiteral("Invalid token");

    IpcClient client;
    CoreStartWatch watch(&client);
    watch.setGraceMs(60'000);
    watch.setCheckIntervalMs(60'000);   // not from a tick: from the refusal itself

    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    watch.restart();
    QTRY_COMPARE_WITH_TIMEOUT(watch.problem(), Problem::Refused, 3000);
}

void tst_IpcBusyStates::watch_clearsWhenTheCoreAnswers()
{
    MockCore core;
    QVERIFY(core.listen());
    core.answerHandshake = false;

    IpcClient client;
    client.setTimeouts(150, 30'000, 10'000);
    CoreStartWatch watch(&client);
    watch.setCheckIntervalMs(20);
    watch.setGraceMs(200);
    QList<Problem> reported;
    connect(&watch, &CoreStartWatch::problemChanged, this,
            [&reported](Problem problem) { reported.append(problem); });

    client.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    watch.restart();
    QTRY_COMPARE_WITH_TIMEOUT(watch.problem(), Problem::NoAnswer, 3000);

    // The core was only busy. It answers on the connection that waited (#200),
    // and the box comes down by itself.
    core.answerHandshake = true;
    const IpcMessage hello = core.last(IpcMsgType::Handshake);
    IpcMessage ok(IpcMsgType::HandshakeOk, hello.seqId());
    ok.append(QStringLiteral("1.0"));
    ok.append(QStringLiteral("mock core"));
    ok.append(QStringLiteral("session-1"));
    ok.append(false);
    ok.append(QString());
    core.push(ok);
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 8000);
    QCOMPARE(core.connections, 1);
    QCOMPARE(watch.problem(), Problem::None);
    QCOMPARE(reported, (QList<Problem>{Problem::NoAnswer, Problem::None}));
}

QTEST_GUILESS_MAIN(tst_IpcBusyStates)
#include "tst_IpcBusyStates.moc"
