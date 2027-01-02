/// @file tst_Ed3kBridge.cpp
/// @brief The daemon side of the ed3k node: GetEd3kStatus (Ed3kBridge) and its bandwidth
/// (BandwidthCoordinator: limits handed to the node, its bytes counted).

#include "BandwidthCoordinator.h"
#include "Ed3kBridge.h"
#include "Ed3kCredit.h"
#include "Ed3kCreditBridge.h"
#include "Ed3kDownloads.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kHosterBridge.h"
#include "Ed3kHosterJoin.h"
#include "Ed3kPaid.h"
#include "Ed3kResolver.h"
#include "Ed3kPaidBridge.h"
#include "Ed3kSession.h"
#include "Ed3kSets.h"
#include "Ed3kSetsBridge.h"
#include "Ed3kStore.h"

#include "prefs/Preferences.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QScopeGuard>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <QBuffer>
#include <QImage>
#include <QTimer>

using namespace eMule;
using eMule::ed3k::Ed3kSession;
using eMule::ed3k::Ed3kSettings;
using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

/// solveTest answers with the text of a fake solver; everything else fails
class CaptchaResolver : public eMule::ed3k::Ed3kResolver {
public:
    using Ev = eMule::ed3k::ResolverEvent;
    struct Ask {
        QString solver;
        QString type;
        QByteArray image;
    };
    QList<Ask> asks;
    bool ready = true;
    bool solves = true;
    QList<eMule::ed3k::ResolverLink> containerLinks;   ///< empty: cannot be read

    bool available() const override { return ready; }
    QString unavailableReason() const override { return {}; }
    QString description() const override { return QStringLiteral("fake"); }
    TaskId match(const QString&) override { return failed(); }
    TaskId check(const QString&, const std::optional<eMule::ed3k::ResolverAccount>&) override { return failed(); }
    TaskId expand(const QString&) override { return failed(); }
    TaskId openContainer(const QString&) override
    {
        if (containerLinks.isEmpty())
            return failed();
        Ev e;
        e.kind = Ev::Kind::Links;
        e.links = containerLinks;
        return later(e);
    }
    TaskId open(const QString&, const std::optional<eMule::ed3k::ResolverAccount>&, const QString&, std::uint64_t) override
    {
        return failed();
    }
    TaskId accountCheck(const QString&, const eMule::ed3k::ResolverAccount&) override { return failed(); }
    TaskId sites(const QString&) override { return failed(); }
    TaskId setSolverAccounts(const QList<eMule::ed3k::SolverAccount>&) override { return failed(); }
    TaskId solveTest(const QString& solver, const QString& type, const QByteArray& image) override
    {
        asks.append({solver, type, image});
        Ev e;
        if (solves) {
            e.kind = Ev::Kind::Solved;
            e.text = QString::fromLatin1(image).section(u':', 1);   // the dummy image carries its answer
            e.host = solver.isEmpty() ? QStringLiteral("2captcha.com") : solver;
        } else {
            e.kind = Ev::Kind::Failed;
            e.code = QStringLiteral("unsolved");
        }
        return later(e);
    }
    void answerPuzzle(std::uint64_t, const QString&) override {}
    void cancel(TaskId) override {}
    void setAskPuzzles(bool) override {}
    void setProxy(const QString&) override {}

private:
    TaskId next = 1;
    TaskId later(const Ev& e)
    {
        const TaskId t = next++;
        // a progress event first: only the last one answers
        Ev status;
        status.kind = Ev::Kind::Status;
        QTimer::singleShot(0, this, [this, t, status, e] {
            emit taskEvent(t, status);
            emit taskEvent(t, e);
        });
        return t;
    }
    TaskId failed()
    {
        Ev e;
        e.kind = Ev::Kind::Failed;
        e.code = QStringLiteral("failed");
        return later(e);
    }
};

} // namespace

class tst_Ed3kBridge : public QObject {
    Q_OBJECT

private slots:
    void cleanup();
    void statusWithoutNode();
    void offWritesNoEd3kState();
    void statusOfARunningNode();
    void onlyTheEd3kBlockIsAnswered();
    void coordinatorLimitsAndCountsTheNode();
    void coordinatorLeavesOutNetworksNotLimited();
    void coordinatorSizesEd3kSlotsFromTheShare();
    void theOtherLinksReachTheNode();
    void theKadWindowSeesTheNode();
    void declinedRecordsAreEditedOverIpc();
    /// SolveCaptcha (1271): a dummy captcha to the solvers, answered once they are done
    void solveCaptchaGoesToTheSolvers();
    /// OpenHosterContainer (1109) with `add`: the core adds the links, no GUI is asked
    void containerLinksAreAddedByTheCore();

private:
    static Ed3kSettings loopback(const QString& dir);
    /// A bootstraps from B. true: A has B as a contact.
    static bool connectPair(Ed3kSession& a, Ed3kSession& b);
};

void tst_Ed3kBridge::cleanup()
{
    Ed3kBridge::setSession(nullptr);
}

void tst_Ed3kBridge::statusWithoutNode()
{
    const QCborMap m = Ed3kBridge::statusToCbor();
    QCOMPARE(m.value(QStringLiteral("available")).toBool(), true);
    QCOMPARE(m.value(QStringLiteral("running")).toBool(), false);

    // a session that is not running: running false, no stats
    Ed3kSession s;
    Ed3kBridge::setSession(&s);
    const QCborMap off = Ed3kBridge::statusToCbor();
    QCOMPARE(off.value(QStringLiteral("running")).toBool(), false);
    QCOMPARE(off.value(QStringLiteral("udpPort")).toInteger(), 0);
    QVERIFY(!off.contains(QStringLiteral("stats")));
}

void tst_Ed3kBridge::offWritesNoEd3kState()
{
    // #88: ed3k switched off, the requests that would write state are refused and
    // config/ed3k is never created; reads still answer
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString cfg = tmp.filePath(QStringLiteral("cfg"));
    const QString ed3kDir = eMule::ed3k::stateDir(cfg);
    const bool wasOn = thePrefs.ed3kEnabled();
    thePrefs.setEd3kEnabled(false);

    Ed3kSession s;   // never started, as in the daemon while off
    eMule::ed3k::Ed3kDownloads downloads(s, cfg);
    eMule::ed3k::Ed3kCredit credit(s, cfg);
    eMule::ed3k::Ed3kPaid paid(s, cfg);
    eMule::ed3k::Ed3kSets sets(s, downloads, cfg);
    eMule::ed3k::Ed3kHosterJoin hoster(s, cfg);
    Ed3kBridge::setSession(&s);
    Ed3kDownloadsBridge::setDownloads(&downloads);
    Ed3kCreditBridge::setCredit(&credit);
    Ed3kPaidBridge::setPaid(&paid);
    Ed3kSetsBridge::setSets(&sets, nullptr, nullptr);
    Ed3kHosterBridge::setHoster(&hoster, nullptr, nullptr);

    const auto ask = [](IpcMsgType type, const QList<QCborValue>& fields) {
        IpcMessage msg(type, 7);
        for (const QCborValue& f : fields)
            msg.append(f);
        std::optional<IpcMessage> answer;
        const bool handled = Ed3kBridge::handleRequest(msg, [&](const IpcMessage& r) { answer = r; });
        return std::pair{handled, answer};
    };
    const auto refused = [&](IpcMsgType type, const QList<QCborValue>& fields) {
        const auto [handled, answer] = ask(type, fields);
        return handled && answer && answer->type() == IpcMsgType::Result && !answer->fieldBool(0);
    };
    const QString root(64, QLatin1Char('a'));
    QVERIFY(refused(IpcMsgType::AddEd3kDownload, {root, 1000, QStringLiteral("x.bin"), 0, false}));
    QVERIFY(refused(IpcMsgType::AddEd3kDownloadLink, {QStringLiteral("ed3k:file?x"), 0, false}));
    QVERIFY(refused(IpcMsgType::Ed3kDownloadControl, {root, 5}));
    QVERIFY(refused(IpcMsgType::NewEd3kCreditKey, {}));
    QVERIFY(refused(IpcMsgType::ImportEd3kCreditKey, {QStringLiteral("00")}));
    QVERIFY(refused(IpcMsgType::SetEd3kPassReports, {false}));
    QVERIFY(refused(IpcMsgType::FollowEd3kSet, {QStringLiteral("ed3k:set?x"), 0}));
    QVERIFY(refused(IpcMsgType::AddHosterLinks, {QStringLiteral("https://fake.example/f/1")}));
    // a Click'n'Load post reaches the hoster bridge (1139, outside its first block)
    QVERIFY(refused(IpcMsgType::AddClickNLoad, {QStringLiteral("https://fake.example/f/1")}));
    QVERIFY(refused(IpcMsgType::DownloadJavaRuntime, {}));
    // reads answer
    QVERIFY(!refused(IpcMsgType::GetEd3kDownloads, {}));
    QVERIFY(!refused(IpcMsgType::GetHosterItems, {}));
    QVERIFY(!refused(IpcMsgType::GetEd3kPaid, {}));
    QVERIFY(!QFileInfo::exists(ed3kDir));

    // the same request with ed3k on does write: the test above is not empty
    thePrefs.setEd3kEnabled(true);
    QVERIFY(!refused(IpcMsgType::SetEd3kPassReports, {false}));
    QVERIFY(QFileInfo::exists(ed3kDir));
    eMule::ed3k::flushBlobWrites();   // paid.json on disk before tmp goes, else written into it at exit

    Ed3kDownloadsBridge::setDownloads(nullptr);
    Ed3kCreditBridge::setCredit(nullptr);
    Ed3kPaidBridge::setPaid(nullptr);
    Ed3kSetsBridge::setSets(nullptr, nullptr, nullptr);
    Ed3kHosterBridge::setHoster(nullptr, nullptr, nullptr);
    thePrefs.setEd3kEnabled(wasOn);
}

void tst_Ed3kBridge::statusOfARunningNode()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    QVERIFY(connectPair(a, b));
    Ed3kBridge::setSession(&a);

    const QCborMap m = Ed3kBridge::statusToCbor();
    QCOMPARE(m.value(QStringLiteral("running")).toBool(), true);
    QCOMPARE(m.value(QStringLiteral("udpPort")).toInteger(), qint64(a.udpPort()));
    QCOMPARE(m.value(QStringLiteral("nodeId")).toString(), a.nodeIdHex());
    QVERIFY(m.value(QStringLiteral("contacts")).toInteger() > 0);
    // address class per family, router duty
    QVERIFY(m.contains(QStringLiteral("class4")));
    QVERIFY(m.contains(QStringLiteral("class6")));
    QVERIFY(m.contains(QStringLiteral("router")));
    QVERIFY(m.value(QStringLiteral("wireSent")).toInteger() > 0);
    QVERIFY(m.value(QStringLiteral("wireRecv")).toInteger() > 0);
    const QCborMap stats = m.value(QStringLiteral("stats")).toMap();
    for (const char* key : {"connections", "lookups", "records", "recordBytes", "published", "queueLen",
                            "bannedNodes", "bannedHosts", "sentFile", "sentOther", "recvFile", "recvOther"})
        QVERIFY2(stats.contains(QString::fromLatin1(key)), key);

    // the same map through IPC
    IpcMessage answer;
    QVERIFY(Ed3kBridge::handleRequest(IpcMessage(IpcMsgType::GetEd3kStatus, 4),
                                      [&answer](const IpcMessage& r) { answer = r; }));
    QCOMPARE(answer.type(), IpcMsgType::Result);
    QCOMPARE(answer.seqId(), 4);
    QVERIFY(answer.fieldBool(0));
    QCOMPARE(answer.fieldMap(1).value(QStringLiteral("nodeId")).toString(), a.nodeIdHex());
    a.stop();
    b.stop();
}

void tst_Ed3kBridge::onlyTheEd3kBlockIsAnswered()
{
    int replies = 0;
    IpcMessage last;
    const auto reply = [&](const IpcMessage& r) {
        ++replies;
        last = r;
    };
    QVERIFY(!Ed3kBridge::handleRequest(IpcMessage(IpcMsgType::GetBtStatus, 1), reply));
    QVERIFY(!Ed3kBridge::handleRequest(IpcMessage(IpcMsgType::PushEd3kStatus, 0), reply));
    QCOMPARE(replies, 0);
    // a number of the block not known (yet): an error, not silence
    // QVERIFY(Ed3kBridge::handleRequest(IpcMessage(static_cast<IpcMsgType>(1049), 2), reply));
    // (was 1049: AddEd3kCacheLink since batch 15; every free number is inside a sub-block now,
    // whose bridge answers a failure: 1149 of the downloads')
    // (1149 is GetEd3kFileLinks now; 1219: free, after the Link Grabber's 1210-1218)
    // (1219 is GetHosterAccountHosts now; 1229: free, last of the account dialogs' 1219-1229)
    QVERIFY(Ed3kBridge::handleRequest(IpcMessage(static_cast<IpcMsgType>(1229), 2), reply));
    QCOMPARE(replies, 1);
    QCOMPARE(last.type(), IpcMsgType::Error);
    // room media requests (1250-1253) reach the bridge: they once sat in the push block
    for (const auto t : {IpcMsgType::SetEd3kRoomLimits, IpcMsgType::PostEd3kRoomMedia, IpcMsgType::GetEd3kRoomMedia,
                         IpcMsgType::FetchEd3kRoomMedia, IpcMsgType::GetEd3kRooms,
                         // set options and ed3k folders: left out of the block once as well
                         IpcMsgType::SetEd3kSetFilter, IpcMsgType::SetEd3kSetFolder, IpcMsgType::OpenEd3kFolder,
                         IpcMsgType::AcceptEd3kFolder, IpcMsgType::GetEd3kSet, IpcMsgType::GetEd3kFolderFiles,
                         IpcMsgType::GetEd3kOwnSetFile})
        QVERIFY2(Ed3kBridge::isEd3kRequest(t), qPrintable(QString::number(int(t))));
}

void tst_Ed3kBridge::coordinatorLimitsAndCountsTheNode()
{
    const uint32 maxDownBefore = thePrefs.maxDownload();
    const uint32 maxUpBefore = thePrefs.maxUpload();
    thePrefs.setMaxDownload(200);
    thePrefs.setMaxUpload(50);

    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    {
        BandwidthCoordinator bw(nullptr, nullptr);
        bw.setEd3k(&a);
        bw.start();   // the first sample is the baseline
        QCOMPARE(BandwidthCoordinator::instance(), &bw);
        // nothing else busy: the node may use eMule's whole line
        QCOMPARE(bw.snapshot().ed3kDownKb, qint64(200));
        QCOMPARE(bw.snapshot().ed3kUpKb, qint64(50));
        QCOMPARE(a.limits().down, std::uint64_t(200 * 1024));
        QCOMPARE(a.limits().up, std::uint64_t(50 * 1024));

        // traffic between two ticks: rates, and eD2K yields what ed3k receives
        QVERIFY(connectPair(a, b));
        QTest::qWait(20);
        bw.tick();
        const auto& s = bw.snapshot();
        QVERIFY(s.ed3kUpRate > 0);
        QVERIFY(s.ed3kDownRate > 0);
        const qint64 ed2kDown = std::max<qint64>(1, 200 - s.ed3kDownRate / 1024);
        QCOMPARE(qint64(thePrefs.maxDownloadForEd2k()), ed2kDown);
        QCOMPARE(s.ed2kDownKb, ed2kDown);

        // the status carries the coordinator's rates and the node's limits
        Ed3kBridge::setSession(&a);
        const QCborMap m = Ed3kBridge::statusToCbor();
        QCOMPARE(m.value(QStringLiteral("rateDown")).toInteger(), s.ed3kDownRate);
        QCOMPARE(m.value(QStringLiteral("limitDownKb")).toInteger(), qint64(200));
        QCOMPARE(m.value(QStringLiteral("limitUpKb")).toInteger(), qint64(50));

        // a new line reaches the node at the next tick
        thePrefs.setMaxDownload(100);
        bw.tick();
        QCOMPARE(a.limits().down, std::uint64_t(100 * 1024));

        // the UL:DL ratio (10x of 50) holds eD2K + ed3k only: hosters keep the whole limit
        quint64 hosterRate = 0;
        bw.setHosterDownload([] { return std::pair<bool, quint64>{false, 0}; },
                             [&hosterRate](quint64 bytes) { hosterRate = bytes; });
        thePrefs.setMaxDownload(5000);
        bw.tick();
        QCOMPARE(thePrefs.maxDownload(), uint32(5000));
        QCOMPARE(a.limits().down, std::uint64_t(500 * 1024));
        QVERIFY(bw.snapshot().ed2kDownKb <= 500);
        QVERIFY(hosterRate > 4000 * 1024);
        bw.setHosterDownload({}, {});
        thePrefs.setMaxDownload(100);
        bw.tick();
    }
    // stopped: the global line, unshared
    QCOMPARE(a.limits().down, std::uint64_t(100 * 1024));
    QCOMPARE(BandwidthCoordinator::instance(), nullptr);
    QCOMPARE(thePrefs.maxDownloadForEd2k(), uint32(100));

    a.stop();
    b.stop();
    thePrefs.setMaxDownload(maxDownBefore);
    thePrefs.setMaxUpload(maxUpBefore);
}

void tst_Ed3kBridge::coordinatorLeavesOutNetworksNotLimited()
{
    const uint32 maxDownBefore = thePrefs.maxDownload();
    const uint32 maxUpBefore = thePrefs.maxUpload();
    thePrefs.setMaxDownload(1000);
    thePrefs.setMaxUpload(100);
    QVERIFY(thePrefs.globalLimitHoster());   // default: limited, as before the switch
    {
        BandwidthCoordinator bw(nullptr, nullptr);
        quint64 downRate = 1;
        quint64 upRate = 1;
        const auto busy = [] { return std::pair<bool, quint64>{true, 0}; };
        bw.setHosterDownload(busy, [&downRate](quint64 bytes) { downRate = bytes; });
        bw.setHosterUpload(busy, [&upRate](quint64 bytes) { upRate = bytes; });
        bw.start();
        QCOMPARE(downRate, quint64(1000 * 1024));
        QCOMPARE(upRate, quint64(100 * 1024));
        QVERIFY(thePrefs.maxDownloadForEd2k() < 1000);   // a busy hoster holds part of the line
        QVERIFY(thePrefs.ed2kUploadBudget() < 100);

        // out of the limits: none for the hosters, eD2K has the whole line
        thePrefs.setGlobalLimitHoster(false);
        bw.tick();
        QCOMPARE(downRate, quint64(0));
        QCOMPARE(upRate, quint64(0));
        QCOMPARE(thePrefs.maxDownloadForEd2k(), uint32(1000));
        QCOMPARE(bw.snapshot().ed2kUpKb, qint64(100));
        QVERIFY(bw.transferring());   // still seen as busy

        // its own caps hold, above the global limits too
        bw.setHosterDownLimits(25, 3000);
        bw.setHosterLimits(25, 200);
        bw.tick();
        QCOMPARE(downRate, quint64(3000 * 1024));
        QCOMPARE(upRate, quint64(200 * 1024));

        // back in: the tighter of the two
        thePrefs.setGlobalLimitHoster(true);
        bw.tick();
        QCOMPARE(downRate, quint64(1000 * 1024));
        QCOMPARE(upRate, quint64(100 * 1024));

        thePrefs.setGlobalLimitHoster(false);
    }
    thePrefs.setGlobalLimitHoster(true);
    thePrefs.setMaxDownload(maxDownBefore);
    thePrefs.setMaxUpload(maxUpBefore);
}

void tst_Ed3kBridge::coordinatorSizesEd3kSlotsFromTheShare()
{
    // 25 KB/s a slot, at least 2 (Protocol.md §12.5); no limit: the node chooses
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(0), 0u);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(10), 2u);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(250), 10u);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(1000), 40u);
    // Options' slot speed as for eD2K, kept inside §12.5's 9 KB/s..5 MB/s
    const uint32 rateBefore = thePrefs.uploadSlotTargetRate();
    thePrefs.setUploadSlotTargetRate(50);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(1000), 20u);
    thePrefs.setUploadSlotTargetRate(12);   // the pref's floor
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(120), 10u);
    thePrefs.setUploadSlotTargetRate(200);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(1000), 5u);   // was 55 at most
    thePrefs.setUploadSlotTargetRate(rateBefore);
    // capped: eD2K's 150 less its holders, a third of the connections, at least 2
    const uint16 connsBefore = thePrefs.maxConnections();
    thePrefs.setMaxConnections(800);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(50000), 150u);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(50000, 40), 110u);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(50000, 150), 2u);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(1000, 140), 10u);
    thePrefs.setMaxConnections(90);
    QCOMPARE(BandwidthCoordinator::ed3kSlotsFor(50000), 30u);
    thePrefs.setMaxConnections(connsBefore);
    // re-applied on a move of 10 % (at least 1) or on/off, not on the share's tick jitter
    QVERIFY(!BandwidthCoordinator::ed3kSlotsMoved(1968, 1968));
    QVERIFY(!BandwidthCoordinator::ed3kSlotsMoved(1968, 1942));
    QVERIFY(BandwidthCoordinator::ed3kSlotsMoved(1968, 1700));
    QVERIFY(BandwidthCoordinator::ed3kSlotsMoved(10, 11));
    QVERIFY(BandwidthCoordinator::ed3kSlotsMoved(0, 2));
    QVERIFY(BandwidthCoordinator::ed3kSlotsMoved(40, 0));

    const uint32 maxUpBefore = thePrefs.maxUpload();
    thePrefs.setMaxUpload(250);
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    {
        BandwidthCoordinator bw(nullptr, nullptr);
        bw.setEd3k(&a);
        bw.start();
        // an idle node gets the slots of its share, not 2 for the rate it has not reached
        QCOMPARE(bw.snapshot().ed3kUpKb, qint64(250));
        // nobody else uploads: others' paths may have their share of the line
        QCOMPARE(bw.snapshot().ed3kRelayUpKb, qint64(250) * thePrefs.ed3kHopShare() / 100);
        const auto q = a.uploadQueueStats();
        QVERIFY(q.has_value());
        QCOMPARE(q->slotCount, 10u);
        QCOMPARE(q->holders, 0u);
    }
    a.stop();
    thePrefs.setMaxUpload(maxUpBefore);
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

// batch 15 (Ed3kLinksBridge): an ed3k:node link bootstraps, a node list file that is none is
// refused, an ed3k:cache link is configured and kept in the pref (or refused, pref unchanged);
// the pref's links go to the node at its next start
void tst_Ed3kBridge::theOtherLinksReachTheNode()
{
    const auto ask = [](IpcMsgType t, const QCborValue& arg) {
        IpcMessage m(t, 7);
        m.append(arg);
        IpcMessage out;
        if (!Ed3kBridge::handleRequest(m, [&out](const IpcMessage& r) { out = r; }))
            out = IpcMessage(IpcMsgType::GetBtStatus, 0);   // not taken
        return out;
    };
    const QStringList cacheBefore = thePrefs.ed3kCacheServers();
    thePrefs.setEd3kCacheServers({});
    const auto restore = qScopeGuard([&] { thePrefs.setEd3kCacheServers(cacheBefore); });
    // no node: failure 0
    IpcMessage none = ask(IpcMsgType::OpenEd3kNodeLink, QStringLiteral("ed3k:node?id=00&ep=1.2.3.4:5"));
    QCOMPARE(none.type(), IpcMsgType::Result);
    QVERIFY(!none.fieldBool(0));
    QCOMPARE(none.fieldMap(1).value(QStringLiteral("error")).toInteger(), 0);

    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kBridge::setSession(&a);
    QCOMPARE(a.contactCount(), 0u);
    const QString link = QStringLiteral("ed3k:node?id=%1&ep=127.0.0.1:%2").arg(b.nodeIdHex().toLower()).arg(b.udpPort());
    const IpcMessage node = ask(IpcMsgType::OpenEd3kNodeLink, link);
    QVERIFY2(node.fieldBool(0), qPrintable(QString::number(node.fieldMap(1).value(QStringLiteral("error")).toInteger())));
    QTRY_VERIFY_WITH_TIMEOUT(a.contactCount() > 0, 20000);
    QVERIFY(!ask(IpcMsgType::OpenEd3kNodeLink, QStringLiteral("ed3k:node?id=zz")).fieldBool(0));
    // bootstrap.md §3 "By hand": not a node list
    const IpcMessage file = ask(IpcMsgType::OpenEd3kNodeListFile, QCborValue(QByteArray("not a node list")));
    QCOMPARE(file.type(), IpcMsgType::Result);
    QVERIFY(!file.fieldBool(0));
    QVERIFY(file.fieldMap(1).value(QStringLiteral("error")).toInteger() < 0);
    // http-source.md §4.1: configured with the others and kept, or refused and not kept
    const QString cache = QStringLiteral("ed3k:cache?url=https%3A%2F%2Fcache.example.com&key=k3yk3y&kid=main");
    const IpcMessage added = ask(IpcMsgType::AddEd3kCacheLink, cache);
    QCOMPARE(added.type(), IpcMsgType::Result);
    if (added.fieldBool(0))
        QCOMPARE(thePrefs.ed3kCacheServers(), QStringList{cache});
    else
        QVERIFY(thePrefs.ed3kCacheServers().isEmpty());
    const IpcMessage bad = ask(IpcMsgType::AddEd3kCacheLink, QStringLiteral("ed3k:cache?url=ftp%3A%2F%2Fx&key="));
    QVERIFY(!bad.fieldBool(0));
    QCOMPARE(thePrefs.ed3kCacheServers().size(), added.fieldBool(0) ? 1 : 0);
    a.stop();
    b.stop();
}

// GetEd3kDeclined / SetEd3kDeclined (1208, 1209): decline.txt of the core, counts loaded
void tst_Ed3kBridge::declinedRecordsAreEditedOverIpc()
{
    const auto ask = [](IpcMsgType t, const QList<QCborValue>& args = {}) {
        IpcMessage m(t, 9);
        for (const QCborValue& a : args)
            m.append(a);
        IpcMessage out;
        if (!Ed3kBridge::handleRequest(m, [&out](const IpcMessage& r) { out = r; }))
            out = IpcMessage(IpcMsgType::GetBtStatus, 0);   // not taken
        return out;
    };
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    Ed3kBridge::setSession(&a);
    const QString text = QStringLiteral("# test\n%1\ned2k:%2\nkind:SOURCE\nkind:nope\nsome words\n")
                             .arg(QString(64, u'e'), QString(32, u'f'));
    const IpcMessage set = ask(IpcMsgType::SetEd3kDeclined, {text});
    QCOMPARE(set.type(), IpcMsgType::Result);
    QVERIFY(set.fieldBool(0));
    const QCborMap loaded = set.fieldMap(1).value(QStringLiteral("loaded")).toMap();
    QCOMPARE(loaded.value(QStringLiteral("roots")).toInteger(), 1);
    QCOMPARE(loaded.value(QStringLiteral("ed2k")).toInteger(), 1);
    QCOMPARE(loaded.value(QStringLiteral("kinds")).toInteger(), 1);
    QCOMPARE(loaded.value(QStringLiteral("keywords")).toInteger(), 1);
    QCOMPARE(set.fieldMap(1).value(QStringLiteral("invalid")).toArray().size(), 1);
    QVERIFY(set.fieldMap(1).value(QStringLiteral("running")).toBool());
    // the node took it at once; the file is the session's
    QCOMPARE(a.declined().ed2k.size(), std::size_t(1));
    QVERIFY(QFileInfo::exists(QDir(a.stateDir()).filePath(QString::fromLatin1(eMule::ed3k::kDeclineFile))));
    const IpcMessage get = ask(IpcMsgType::GetEd3kDeclined);
    QVERIFY(get.fieldBool(0));
    QCOMPARE(get.fieldMap(1).value(QStringLiteral("text")).toString(), text);
    a.stop();
}

Ed3kSettings tst_Ed3kBridge::loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    return s;
}

// the Kad window (Ed3kKadBridge, 1200-1204): contacts, lookups and their graph, the export
void tst_Ed3kBridge::theKadWindowSeesTheNode()
{
    const auto ask = [](IpcMsgType t, const QList<QCborValue>& args = {}) {
        IpcMessage m(t, 9);
        for (const QCborValue& a : args)
            m.append(a);
        IpcMessage out;
        if (!Ed3kBridge::handleRequest(m, [&out](const IpcMessage& r) { out = r; }))
            out = IpcMessage(IpcMsgType::GetBtStatus, 0);   // not taken
        return out;
    };
    Ed3kBridge::setSession(nullptr);
    for (IpcMsgType t : {IpcMsgType::GetEd3kKadContacts, IpcMsgType::GetEd3kKadLookups, IpcMsgType::GetEd3kKadLookupGraph,
                         IpcMsgType::ExportEd3kNodeList, IpcMsgType::FetchEd3kNodeLists,
                         IpcMsgType::RecheckEd3kFirewall}) {
        const IpcMessage none = ask(t, {0});
        QCOMPARE(none.type(), IpcMsgType::Result);
        QVERIFY(!none.fieldBool(0));
        QCOMPARE(none.fieldMap(1).value(QStringLiteral("error")).toInteger(), 0);
    }

    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    QVERIFY(connectPair(a, b));
    Ed3kBridge::setSession(&a);
    QTRY_VERIFY_WITH_TIMEOUT(a.contactCount() > 0, 20000);

    const IpcMessage contacts = ask(IpcMsgType::GetEd3kKadContacts);
    QVERIFY(contacts.fieldBool(0));
    bool sawB = false;
    for (const auto& v : contacts.fieldArray(1)) {
        const QCborMap c = v.toMap();
        sawB |= c.value(QStringLiteral("id")).toString().compare(b.nodeIdHex(), Qt::CaseInsensitive) == 0;
        QCOMPARE(c.value(QStringLiteral("ip")).toString(), QStringLiteral("127.0.0.1"));
        QCOMPARE(c.value(QStringLiteral("family")).toInteger(), 4);
    }
    QVERIFY(sawB);
    // the recheck is taken by a running node
    QVERIFY(ask(IpcMsgType::RecheckEd3kFirewall).fieldBool(0));
    // the first contact's lookups, and the graph of one of them
    const IpcMessage lookups = ask(IpcMsgType::GetEd3kKadLookups);
    QVERIFY(lookups.fieldBool(0));
    QVERIFY(!lookups.fieldArray(1).isEmpty());
    const qint64 id = lookups.fieldArray(1).first().toMap().value(QStringLiteral("id")).toInteger();
    const IpcMessage graph = ask(IpcMsgType::GetEd3kKadLookupGraph, {id});
    QVERIFY(graph.fieldBool(0));
    QVERIFY(!graph.fieldArray(1).isEmpty());
    QVERIFY(!ask(IpcMsgType::GetEd3kKadLookupGraph, {qint64(1) << 60}).fieldBool(0));
    // no Ed3kBootstrap: export and fetch refused
    QVERIFY(!ask(IpcMsgType::ExportEd3kNodeList, {QStringLiteral("x")}).fieldBool(0));
    a.stop();
    b.stop();
    Ed3kBridge::setSession(nullptr);
}

bool tst_Ed3kBridge::connectPair(Ed3kSession& a, Ed3kSession& b)
{
    const auto bId = b.nodeId();
    if (!bId || !a.engine())
        return false;
    const ::ed3k::Node bNode{*bId, ::ed3k::Address::v4(127, 0, 0, 1, b.udpPort())};
    bool started = false;
    a.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
        started = e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1}).has_value();
    });
    if (!started)
        return false;
    QDeadlineTimer deadline(20000);
    while (a.contactCount() == 0 && !deadline.hasExpired())
        QTest::qWait(50);
    return a.contactCount() > 0;
}

void tst_Ed3kBridge::containerLinksAreAddedByTheCore()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const bool wasOn = thePrefs.ed3kEnabled();
    const Ed3kHosterPrefs wasHoster = thePrefs.ed3kHoster();
    const auto restore = qScopeGuard([&] {
        Ed3kHosterBridge::setHoster(nullptr, nullptr, nullptr);
        thePrefs.setEd3kHoster(wasHoster);
        thePrefs.setEd3kEnabled(wasOn);
    });
    thePrefs.setEd3kEnabled(true);
    Ed3kHosterPrefs h = wasHoster;
    h.enabled = true;
    thePrefs.setEd3kHoster(h);

    Ed3kSession s;
    eMule::ed3k::Ed3kHosterJoin hoster(s, tmp.path());
    CaptchaResolver resolver;
    hoster.setResolver(&resolver);
    hoster.setConfig(h, tmp.path(), tmp.path());
    Ed3kHosterBridge::setHoster(&hoster, &resolver, nullptr);
    int asked = 0;   // PushHosterLinks: a GUI would ask
    Ed3kHosterBridge::connectPushes(hoster, [&asked](const IpcMessage& m) { asked += m.type() == IpcMsgType::PushHosterLinks; });

    const auto open = [](bool add, std::optional<IpcMessage>& answer) {
        IpcMessage msg(IpcMsgType::OpenHosterContainer, 7);
        msg.append(QStringLiteral("links.dlc"));
        msg.append(QCborValue(QByteArray("x")));
        msg.append(false);
        if (add)
            msg.append(true);
        QVERIFY(Ed3kBridge::handleRequest(msg, [&answer](const IpcMessage& r) { answer = r; }));
    };
    resolver.containerLinks = {{.url = QStringLiteral("https://fake.example/f/1"), .name = QStringLiteral("a.bin"), .package = QStringLiteral("P")},
                               {.url = QStringLiteral("https://fake.example/f/2"), .name = QStringLiteral("b.bin"), .package = QStringLiteral("P")}};

    std::optional<IpcMessage> answer;
    open(true, answer);
    QVERIFY(!answer);   // once it was read
    QTRY_VERIFY(answer.has_value());
    QVERIFY(answer->fieldBool(0));
    QCOMPARE(answer->seqId(), 7);
    QCOMPARE(answer->field(1).toMap().value(QStringLiteral("added")).toInteger(), 2);
    QCOMPARE(hoster.items().size(), 2);
    QCOMPARE(asked, 0);

    // without it a GUI asks, as before
    answer.reset();
    open(false, answer);
    QVERIFY(answer && answer->field(1).toMap().contains(QStringLiteral("token")));
    QTRY_COMPARE(asked, 1);
    QCOMPARE(hoster.items().size(), 2);

    // not readable: the code comes back
    resolver.containerLinks.clear();
    answer.reset();
    open(true, answer);
    QTRY_VERIFY(answer.has_value());
    QVERIFY(!answer->fieldBool(0));
    QCOMPARE(answer->field(1).toMap().value(QStringLiteral("error")).toString(), QStringLiteral("failed"));
    QCOMPARE(asked, 1);
}

void tst_Ed3kBridge::solveCaptchaGoesToTheSolvers()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const bool wasOn = thePrefs.ed3kEnabled();
    const Ed3kHosterPrefs wasHoster = thePrefs.ed3kHoster();
    const auto restore = qScopeGuard([&] {
        Ed3kHosterBridge::setHoster(nullptr, nullptr, nullptr);
        thePrefs.setEd3kHoster(wasHoster);
        thePrefs.setEd3kEnabled(wasOn);
    });
    thePrefs.setEd3kEnabled(true);
    Ed3kHosterPrefs h = wasHoster;
    h.enabled = true;
    h.solversEnabled = true;
    thePrefs.setEd3kHoster(h);

    Ed3kSession s;
    eMule::ed3k::Ed3kHosterJoin hoster(s, tmp.path());
    CaptchaResolver resolver;
    Ed3kHosterBridge::setHoster(&hoster, &resolver, nullptr);

    int seq = 10;
    // the answer, nullopt while none came yet
    const auto ask = [&](const QList<QCborValue>& fields, std::optional<IpcMessage>& answer) {
        IpcMessage msg(IpcMsgType::SolveCaptcha, ++seq);
        for (const QCborValue& f : fields)
            msg.append(f);
        QVERIFY(Ed3kBridge::handleRequest(msg, [&answer](const IpcMessage& r) { answer = r; }));
    };
    const auto error = [](const std::optional<IpcMessage>& a) {
        return a && !a->fieldBool(0) ? a->field(1).toMap().value(QStringLiteral("error")).toString() : QString();
    };

    // solved later, with the solver that did it
    std::optional<IpcMessage> answer;
    ask({QByteArray("dummy:W7K3P"), QString(), QStringLiteral("Anti-Captcha.com")}, answer);
    QVERIFY(!answer);
    QTRY_VERIFY(answer.has_value());
    QCOMPARE(answer->seqId(), seq);
    QVERIFY(answer->fieldBool(0));
    QCOMPARE(answer->field(1).toMap().value(QStringLiteral("text")).toString(), QStringLiteral("W7K3P"));
    QCOMPARE(answer->field(1).toMap().value(QStringLiteral("solver")).toString(), QStringLiteral("anti-captcha.com"));
    QCOMPARE(resolver.asks.size(), 1);
    QCOMPARE(resolver.asks[0].type, QStringLiteral("IMAGE"));
    QCOMPARE(resolver.asks[0].solver, QStringLiteral("anti-captcha.com"));

    // a named solver skips the local OCR (EMULE_LOCAL_OCR): the paid path answers at once
    const QString kPaid = QStringLiteral("anti-captcha.com");

    // two at once: each asker gets its own text
    std::optional<IpcMessage> a1, a2;
    ask({QByteArray("dummy:AAA"), QString(), kPaid}, a1);
    const int seq1 = seq;
    ask({QByteArray("dummy:BBB"), QString(), kPaid}, a2);
    QTRY_VERIFY(a1 && a2);
    QCOMPARE(a1->seqId(), seq1);
    QCOMPARE(a1->field(1).toMap().value(QStringLiteral("text")).toString(), QStringLiteral("AAA"));
    QCOMPARE(a2->field(1).toMap().value(QStringLiteral("text")).toString(), QStringLiteral("BBB"));

    // the solvers' failure is the error
    resolver.solves = false;
    answer.reset();
    ask({QByteArray("dummy:X"), QString(), kPaid}, answer);
    QTRY_VERIFY(answer.has_value());
    QCOMPARE(error(answer), QStringLiteral("unsolved"));
    resolver.solves = true;

    // refused at once: no image, too big, bad type; nothing reaches the solvers
    const qsizetype before = resolver.asks.size();
    for (const QList<QCborValue>& bad : {QList<QCborValue>{}, QList<QCborValue>{QByteArray(1024 * 1024 + 1, 'x')},
                                         QList<QCborValue>{QByteArray("x"), QStringLiteral("IMAGE;rm")}}) {
        answer.reset();
        ask(bad, answer);
        QCOMPARE(error(answer), QStringLiteral("bad"));
    }
    QCOMPARE(resolver.asks.size(), before);

    // a resolver not ready, solvers off
    resolver.ready = false;
    answer.reset();
    ask({QByteArray("dummy:X"), QString(), kPaid}, answer);
    QCOMPARE(error(answer), QStringLiteral("unavailable"));
    resolver.ready = true;
    h.solversEnabled = false;
    thePrefs.setEd3kHoster(h);
    answer.reset();
    ask({QByteArray("dummy:X"), QString(), kPaid}, answer);
    QCOMPARE(error(answer), QStringLiteral("off"));
    h.solversEnabled = true;
    thePrefs.setEd3kHoster(h);

    // the resolver goes away mid-solve: the asker is told, not left waiting
    answer.reset();
    ask({QByteArray("dummy:X"), QString(), kPaid}, answer);
    QVERIFY(!answer);
    Ed3kHosterBridge::setHoster(&hoster, nullptr, nullptr);
    QCOMPARE(error(answer), QStringLiteral("unavailable"));
    // its late event answers no one twice
    answer.reset();
    QTest::qWait(20);
    QVERIFY(!answer);

    // no solver named: an image the local OCR cannot read still reaches the paid solvers
    Ed3kHosterBridge::setHoster(&hoster, &resolver, nullptr);
    answer.reset();
    ask({QByteArray("dummy:LATE")}, answer);
    QTRY_VERIFY(answer.has_value());
    QCOMPARE(answer->field(1).toMap().value(QStringLiteral("text")).toString(), QStringLiteral("LATE"));

    // "local": the local OCR only, never the paid solvers
    const qsizetype paidAsks = resolver.asks.size();
    QImage blank(86, 32, QImage::Format_Mono);   // an MFC chat captcha's size
    blank.fill(1);
    QByteArray bmp;
    {
        QBuffer buffer(&bmp);
        buffer.open(QIODevice::WriteOnly);
        blank.save(&buffer, "BMP");
    }
    answer.reset();
    ask({bmp, QString(), QStringLiteral("local"), 4}, answer);
#ifdef EMULE_HAVE_LOCAL_OCR
    QTRY_VERIFY(answer.has_value());
    QVERIFY(answer->fieldBool(0));
    QCOMPARE(answer->field(1).toMap().value(QStringLiteral("solver")).toString(), QStringLiteral("local"));
    QCOMPARE(answer->field(1).toMap().value(QStringLiteral("text")).toString().size(), 4);
    answer.reset();
    ask({QByteArray("dummy:X"), QString(), QStringLiteral("local")}, answer);
    QTRY_VERIFY(answer.has_value());
    QCOMPARE(error(answer), QStringLiteral("bad"));
#else
    QCOMPARE(error(answer), QStringLiteral("unavailable"));
#endif
    // a length out of range, a non-image type for "local"
    answer.reset();
    ask({bmp, QString(), QStringLiteral("local"), 17}, answer);
    QCOMPARE(error(answer), QStringLiteral("bad"));
    answer.reset();
    ask({bmp, QStringLiteral("RECAPTCHA_V2"), QStringLiteral("local")}, answer);
    QCOMPARE(error(answer), QStringLiteral("bad"));
    QCOMPARE(resolver.asks.size(), paidAsks);
}

QTEST_GUILESS_MAIN(tst_Ed3kBridge)
#include "tst_Ed3kBridge.moc"
