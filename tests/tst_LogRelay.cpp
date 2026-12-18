/// @file tst_LogRelay.cpp
/// @brief Daemon log buffer and its main-thread forward — eMule::Ipc::LogRelay.
///
/// Qt runs a message handler on whichever thread logged. The daemon used to hand
/// each line to the IPC sockets right there, so a worker-thread line was a
/// cross-thread QTcpSocket write, and ~40 Usenet connections logging at once
/// crashed it. The relay therefore has to:
///
///   - forward only from its own thread, whoever appended;
///   - keep the id order strict and deliver each line exactly once;
///   - defer even an own-thread append, so a line logged inside a broadcast
///     cannot re-enter it;
///   - cost one wakeup per burst, not one per line;
///   - keep the newest kMaxBuffered lines of each channel for SyncLogs, so a busy
///     tab cannot push out the main log.
///
/// LogFeed cuts the lines to the channels one client follows.

#include "LogRelay.h"

#include <QCborArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QSignalSpy>
#include <QTest>
#include <QThread>

#include <mutex>
#include <thread>
#include <vector>

using namespace eMule::Ipc;

namespace {

/// Below kMaxBuffered in total, so the ring never drops a line the test counts.
constexpr int kThreads = 8;
constexpr int kLinesPerThread = 50;

/// Every ready() emission, recorded under a mutex: a regressed relay emitting from
/// its workers must fail the thread check, not race in here.
class Recorder {
public:
    explicit Recorder(QThread* owner) : m_owner(owner) {}

    void record(const std::vector<LogEntry>& entries)
    {
        std::lock_guard lock(m_mutex);
        for (const auto& entry : entries)
            m_ids.push_back(entry.id);
        if (QThread::currentThread() != m_owner)
            ++m_offThread;
    }

    [[nodiscard]] int count() const
    {
        std::lock_guard lock(m_mutex);
        return static_cast<int>(m_ids.size());
    }

    [[nodiscard]] int offThread() const
    {
        std::lock_guard lock(m_mutex);
        return m_offThread;
    }

    [[nodiscard]] std::vector<qint64> ids() const
    {
        std::lock_guard lock(m_mutex);
        return m_ids;
    }

private:
    QThread* m_owner;
    mutable std::mutex m_mutex;
    std::vector<qint64> m_ids;
    int m_offThread = 0;
};

/// Counts queued calls delivered to the object it filters — one per posted flush.
class MetaCallCounter : public QObject {
public:
    int count = 0;

protected:
    bool eventFilter(QObject*, QEvent* event) override
    {
        if (event->type() == QEvent::MetaCall)
            ++count;
        return false;
    }
};

void appendLine(LogRelay& relay, const QString& text)
{
    relay.append(QStringLiteral("emule.usenet"), QtInfoMsg, text);
}

std::vector<LogEntry> linesOf(const QSignalSpy& spy, int emission)
{
    return spy.at(emission).at(0).value<std::vector<LogEntry>>();
}

constexpr int kLog = logChannelBit(LogChannel::Log);
constexpr int kKad = logChannelBit(LogChannel::Kad);
constexpr int kEd3kKad = logChannelBit(LogChannel::Ed3kKad);

} // namespace

class tst_LogRelay : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();

    void workerThreads_forwardOnOwnerThreadOnly();
    void ownerThreadAppend_isDeferred();
    void burst_coalescesIntoOneWakeup();
    void burst_isOneFrame();
    void ring_capsAtMaxAndKeepsNewest();
    void push_carriesWireFields();
    void channels_followTheTabs();
    void busyChannel_keepsTheMainLog();
    void feed_sendsFollowedLinesAndOneNoteForTheRest();
};

void tst_LogRelay::initTestCase()
{
    // QSignalSpy stores the argument as a QVariant.
    qRegisterMetaType<std::vector<LogEntry>>();
}

void tst_LogRelay::workerThreads_forwardOnOwnerThreadOnly()
{
    LogRelay relay;
    Recorder recorder(relay.thread());

    // Direct, so the lambda runs wherever ready() is emitted. An auto connection
    // would queue a stray worker-thread emit back to this thread and hide it.
    connect(&relay, &LogRelay::ready, &relay,
            [&recorder](const std::vector<LogEntry>& entries) { recorder.record(entries); },
            Qt::DirectConnection);

    std::vector<std::jthread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&relay, t] {
            for (int i = 0; i < kLinesPerThread; ++i)
                appendLine(relay, QStringLiteral("worker %1 line %2").arg(t).arg(i));
        });
    }

    // Spins the event loop while the workers still append, so flushes race them.
    QTRY_COMPARE(recorder.count(), kThreads * kLinesPerThread);
    workers.clear();

    QCOMPARE(recorder.offThread(), 0);

    // Each line once, in the order the ids were handed out.
    const auto ids = recorder.ids();
    for (size_t i = 0; i < ids.size(); ++i)
        QCOMPARE(ids[i], qint64(i + 1));
}

void tst_LogRelay::ownerThreadAppend_isDeferred()
{
    LogRelay relay;
    QSignalSpy spy(&relay, &LogRelay::ready);

    // The line IpcServer logs from inside a broadcast. Forwarding it on the spot
    // would re-enter that broadcast, so even its own thread waits for the loop.
    relay.append(QStringLiteral("emule.general"), QtInfoMsg,
                 QStringLiteral("IPC client disconnected"));
    QCOMPARE(spy.count(), 0);

    QCoreApplication::sendPostedEvents(&relay, QEvent::MetaCall);
    QCOMPARE(spy.count(), 1);
}

void tst_LogRelay::burst_coalescesIntoOneWakeup()
{
    LogRelay relay;
    MetaCallCounter wakeups;
    relay.installEventFilter(&wakeups);
    QSignalSpy spy(&relay, &LogRelay::ready);

    // The add that crashed the daemon: ~40 connections logging in one millisecond.
    // This thread sits in join(), so nothing drains between lines.
    std::jthread([&relay] {
        for (int i = 0; i < 40; ++i)
            appendLine(relay, QStringLiteral("NNTP: connecting"));
    }).join();
    QCOMPARE(spy.count(), 0);

    QCoreApplication::sendPostedEvents(&relay, QEvent::MetaCall);
    QCOMPARE(wakeups.count, 1);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(linesOf(spy, 0).size(), size_t(40));

    // The flush re-armed: the next line posts its own instead of being stranded.
    appendLine(relay, QStringLiteral("NNTP: connected"));
    QCoreApplication::sendPostedEvents(&relay, QEvent::MetaCall);
    QCOMPARE(wakeups.count, 2);
    QCOMPARE(spy.count(), 2);
    QCOMPARE(linesOf(spy, 1).size(), size_t(1));
}

void tst_LogRelay::burst_isOneFrame()
{
    LogRelay relay;
    QSignalSpy spy(&relay, &LogRelay::ready);

    // A core in trouble logs by the hundred. A frame per line made the GUI
    // dispatch, lay out and repaint once per line; the burst is one frame now.
    for (int i = 0; i < 300; ++i)
        appendLine(relay, QStringLiteral("NNTP: timeout %1").arg(i));
    QCoreApplication::sendPostedEvents(&relay, QEvent::MetaCall);

    QCOMPARE(spy.count(), 1);
    const auto frames = LogFeed().frames(linesOf(spy, 0));
    QCOMPARE(frames.size(), size_t(1));
    const IpcMessage& msg = frames.front();
    QCOMPARE(msg.type(), IpcMsgType::PushLogBatch);
    const QCborArray rows = msg.fieldArray(0);
    QCOMPARE(rows.size(), 300);
    QCOMPARE(rows.first().toArray().at(0).toInteger(), qint64(1));
    QCOMPARE(rows.last().toArray().at(0).toInteger(), qint64(300));

    // Nothing is sent twice: an idle flush emits no empty frame
    QCoreApplication::sendPostedEvents(&relay, QEvent::MetaCall);
    QCOMPARE(spy.count(), 1);
}

void tst_LogRelay::ring_capsAtMaxAndKeepsNewest()
{
    LogRelay relay;
    const int total = LogRelay::kMaxBuffered + 10;
    for (int i = 1; i <= total; ++i)
        appendLine(relay, QString::number(i));

    const auto all = relay.since(0);
    QCOMPARE(static_cast<int>(all.size()), LogRelay::kMaxBuffered);
    QCOMPARE(all.front().id, qint64(11));
    QCOMPARE(all.front().message, QStringLiteral("11"));
    QCOMPARE(all.back().id, qint64(total));

    // SyncLogs asks from the GUI's checkpoint.
    QCOMPARE(static_cast<int>(relay.since(total - 3).size()), 3);
}

void tst_LogRelay::push_carriesWireFields()
{
    LogRelay relay;
    QSignalSpy spy(&relay, &LogRelay::ready);

    relay.append(QStringLiteral("emule.kad"), QtWarningMsg, QStringLiteral("Kad: firewalled"));
    QCoreApplication::sendPostedEvents(&relay, QEvent::MetaCall);
    QCOMPARE(spy.count(), 1);

    // The row layout IpcClient::replayLogEntries reads, same as a SyncLogs entry.
    const auto frames = LogFeed().frames(linesOf(spy, 0));
    QCOMPARE(frames.size(), size_t(1));
    const IpcMessage& msg = frames.front();
    QCOMPARE(msg.type(), IpcMsgType::PushLogBatch);
    QCOMPARE(msg.seqId(), 0);
    QCOMPARE(msg.fieldArray(0).size(), 1);
    const QCborArray row = msg.fieldArray(0).first().toArray();
    QCOMPARE(row.at(0).toInteger(), qint64(1));
    QCOMPARE(row.at(1).toString(), QStringLiteral("emule.kad"));
    QCOMPARE(row.at(2).toInteger(), qint64(QtWarningMsg));
    QCOMPARE(row.at(3).toString(), QStringLiteral("Kad: firewalled"));
    QVERIFY(qAbs(row.at(4).toInteger() - QDateTime::currentSecsSinceEpoch()) <= 2);
}

void tst_LogRelay::channels_followTheTabs()
{
    const auto of = [](const char* cat, QtMsgType type) { return logChannelOf(QString::fromLatin1(cat), type); };
    QCOMPARE(of("emule.general", QtInfoMsg), LogChannel::Log);
    QCOMPARE(of("emule.general", QtCriticalMsg), LogChannel::Log);
    QCOMPARE(of("emule.general", QtWarningMsg), LogChannel::Verbose);
    QCOMPARE(of("emule.serverv", QtDebugMsg), LogChannel::Verbose);
    QCOMPARE(of("emule.net", QtInfoMsg), LogChannel::Verbose);
    // The status bar's lines must come whatever tab is open
    QCOMPARE(of("emule.status", QtWarningMsg), LogChannel::Log);
    QCOMPARE(of("emule.ed3k", QtWarningMsg), LogChannel::Ed3k);
    QCOMPARE(of("emule.ed3k", QtDebugMsg), LogChannel::Ed3kVerbose);
    QCOMPARE(of("emule.ed3k.kad", QtDebugMsg), LogChannel::Ed3kKad);
    QCOMPARE(of("emule.hoster", QtDebugMsg), LogChannel::HosterVerbose);
    QCOMPARE(of("emule.hoster.upload", QtDebugMsg), LogChannel::HosterUpload);
    QCOMPARE(of("emule.torrent", QtDebugMsg), LogChannel::TorrentVerbose);
}

void tst_LogRelay::busyChannel_keepsTheMainLog()
{
    LogRelay relay;
    relay.append(QStringLiteral("emule.general"), QtInfoMsg, QStringLiteral("first"));
    for (int i = 0; i < 3 * LogRelay::kMaxBuffered; ++i)
        relay.append(QStringLiteral("emule.ed3k.kad"), QtDebugMsg, QStringLiteral("lookup"));
    relay.append(QStringLiteral("emule.general"), QtInfoMsg, QStringLiteral("last"));

    const auto log = relay.since(0, kLog);
    QCOMPARE(log.size(), size_t(2));
    QCOMPARE(log.front().message, QStringLiteral("first"));
    QCOMPARE(relay.since(0, kEd3kKad).size(), size_t(LogRelay::kMaxBuffered));
    QCOMPARE(relay.since(log.front().id, kLog).size(), size_t(1));
    QVERIFY(relay.since(0, kKad).empty());

    // All channels together come back in id order
    const auto all = relay.since(0);
    QCOMPARE(all.size(), size_t(LogRelay::kMaxBuffered + 2));
    for (size_t i = 1; i < all.size(); ++i)
        QVERIFY(all[i - 1].id < all[i].id);

    const auto newest = relay.newestIds();
    QCOMPARE(newest[size_t(LogChannel::Log)], log.back().id);
    QCOMPARE(newest[size_t(LogChannel::Ed3kKad)], log.back().id - 1);
    QCOMPARE(newest[size_t(LogChannel::Kad)], int64_t(0));
}

void tst_LogRelay::feed_sendsFollowedLinesAndOneNoteForTheRest()
{
    LogRelay relay;
    relay.append(QStringLiteral("emule.general"), QtInfoMsg, QStringLiteral("main"));
    relay.append(QStringLiteral("emule.kad"), QtDebugMsg, QStringLiteral("kad"));
    relay.append(QStringLiteral("emule.ed3k.kad"), QtDebugMsg, QStringLiteral("ed3k kad"));
    const auto mixed = relay.since(0);
    const auto kadOnly = relay.since(0, kKad);

    LogFeed feed;
    feed.setChannels(kLog);
    auto frames = feed.frames(mixed);
    QCOMPARE(frames.size(), size_t(2));
    QCOMPARE(frames[0].type(), IpcMsgType::PushLogBatch);
    QCOMPARE(frames[0].fieldArray(0).size(), 1);
    QCOMPARE(frames[0].fieldArray(0).first().toArray().at(3).toString(), QStringLiteral("main"));
    QCOMPARE(frames[1].type(), IpcMsgType::PushLogActivity);
    QCOMPARE(frames[1].fieldInt(0), int64_t(kKad | kEd3kKad));

    // The flood behind it costs nothing
    QVERIFY(feed.frames(kadOnly).empty());

    // Kad opened: its lines come; left again: the next one is news once more
    feed.setChannels(kLog | kKad);
    frames = feed.frames(kadOnly);
    QCOMPARE(frames.size(), size_t(1));
    QCOMPARE(frames[0].type(), IpcMsgType::PushLogBatch);
    feed.setChannels(kLog);
    frames = feed.frames(kadOnly);
    QCOMPARE(frames.size(), size_t(1));
    QCOMPARE(frames[0].fieldInt(0), int64_t(kKad));
}

QTEST_GUILESS_MAIN(tst_LogRelay)
#include "tst_LogRelay.moc"
