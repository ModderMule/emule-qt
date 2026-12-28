/// @file tst_DownloadInsight.cpp
/// @brief Why a download is slow (utils/DownloadDiagnosis) and its sources per network
/// (daemon SourceSummary).

#include "SourceSummary.h"

#include "TestHelpers.h"
#include "utils/Ed3kNat.h"

#include <QCborMap>
#include <QTest>

using namespace eMule;
using R = SlowReason;

namespace {

std::vector<R> reasons(const DownloadFacts& f)
{
    std::vector<R> out;
    for (const SlowFinding& s : diagnoseDownload(f))
        out.push_back(s.reason);
    return out;
}

QCborMap source(const QString& state, qint64 rate = 0, const QString& network = {})
{
    QCborMap m{{QStringLiteral("downloadState"), state}, {QStringLiteral("datarate"), rate}};
    if (!network.isEmpty())
        m.insert(QStringLiteral("network"), network);
    return m;
}

} // namespace

class tst_DownloadInsight : public QObject {
    Q_OBJECT

private slots:
    void aStateThatExplainsItAllIsTheOnlyReason();
    void waitingSourcesCountOnlyWhileNoneSends();
    void theLimitComesFirst();
    void ed2kReasonsOnlyForEd2k();
    void sourceRowsBecomeFacts();
    void oneRowPerNetwork();
    void ed3kIsFirewalledOnlyBehindNatEverywhere();
};

void tst_DownloadInsight::aStateThatExplainsItAllIsTheOnlyReason()
{
    DownloadFacts f{.sources = 3, .queued = 3};
    f.state = DownloadFacts::State::Paused;
    QCOMPARE(reasons(f), std::vector{R::Paused});
    f.state = DownloadFacts::State::Missing;
    QCOMPARE(reasons(f), std::vector{R::FilesMissing});
    f.state = DownloadFacts::State::Complete;
    QVERIFY(reasons(f).empty());
}

void tst_DownloadInsight::waitingSourcesCountOnlyWhileNoneSends()
{
    QCOMPARE(reasons({}), std::vector{R::NoSources});
    DownloadFacts f{.sources = 9, .queued = 5, .queueFull = 3, .noParts = 1};
    QCOMPARE(reasons(f), (std::vector{R::AllQueued, R::QueuesFull, R::NoNeededParts}));
    QCOMPARE(diagnoseDownload(f).front(), (SlowFinding{R::AllQueued, 5, 9}));
    f.sending = 2;
    f.rate = 3000;
    QCOMPARE(diagnoseDownload(f), (std::vector<SlowFinding>{{R::SourcesSlow, 2, 3000}}));
    f.partsMissing = 4;
    QCOMPARE(diagnoseDownload(f).back(), (SlowFinding{R::PartsMissing, 4, 0}));
    // all serve another of our files: not "no sources"
    QCOMPARE(reasons({.otherFile = 2}), std::vector{R::OtherFile});
}

void tst_DownloadInsight::theLimitComesFirst()
{
    DownloadFacts f{.sources = 4, .sending = 4, .rate = 90, .limit = 1000, .totalRate = 950};
    QCOMPARE(reasons(f), (std::vector{R::LimitReached, R::SourcesSlow}));
    f.totalRate = 500;   // room left
    QCOMPARE(reasons(f), std::vector{R::SourcesSlow});
}

void tst_DownloadInsight::ed2kReasonsOnlyForEd2k()
{
    DownloadFacts f{.serverUp = false, .kadUp = true, .sources = 1, .connecting = 1};
    QCOMPARE(reasons(f), std::vector{R::Connecting});
    f.usesEd2k = true;
    QCOMPARE(reasons(f), (std::vector{R::Connecting, R::NoServer}));
    // both off is one reason, not three
    f.kadUp = false;
    f.networkUp = false;
    QCOMPARE(reasons(f), (std::vector{R::NetworkOff, R::Connecting}));
    f = {.usesEd2k = true, .lowId = true, .sources = 2, .lowToLow = 2};
    QCOMPARE(reasons(f), std::vector{R::LowToLow});
}

void tst_DownloadInsight::sourceRowsBecomeFacts()
{
    QCborMap elsewhere = source(QStringLiteral("OnQueue"));
    elsewhere.insert(QStringLiteral("a4af"), true);
    QCborMap full = source(QStringLiteral("OnQueue"));
    full.insert(QStringLiteral("remoteQueueFull"), true);
    DownloadFacts f;
    DownloadInsight::addSourceFacts(f, {source(QStringLiteral("Downloading"), 700), source(QStringLiteral("OnQueue")), full,
                                        source(QStringLiteral("NoNeededParts")), source(QStringLiteral("LowToLowIp")),
                                        source(QStringLiteral("Connecting")), elsewhere,
                                        QCborMap{{QStringLiteral("info"), QStringLiteral("lookup")}}});
    QCOMPARE(f.sources, 6);
    QCOMPARE(f.sending, 1);
    QCOMPARE(f.rate, 700);
    QCOMPARE(f.queued, 1);
    QCOMPARE(f.queueFull, 1);
    QCOMPARE(f.noParts, 1);
    QCOMPARE(f.lowToLow, 1);
    QCOMPARE(f.connecting, 1);
    QCOMPARE(f.otherFile, 1);
}

void tst_DownloadInsight::oneRowPerNetwork()
{
    QCborMap web = source(QStringLiteral("Downloading"), 50);
    web.insert(QStringLiteral("isUrl"), true);
    QCborMap cand = source({}, 30, QStringLiteral("candidate"));
    cand.insert(QStringLiteral("candNet"), QStringLiteral("torrent"));
    cand.insert(QStringLiteral("candSources"), 8);
    cand.insert(QStringLiteral("candProven"), true);
    QCborMap ed2k = source(QStringLiteral("Downloading"), 100);
    ed2k.insert(QStringLiteral("transferredDown"), 4096);
    const QCborArray rows = DownloadInsight::networkRows({ed2k, source(QStringLiteral("OnQueue")), web, cand,
                                                          source(QStringLiteral("OnQueue"), 0, QStringLiteral("ed3k"))});
    QStringList nets;
    for (const auto& r : rows)
        nets << r.toMap().value(QStringLiteral("net")).toString();
    QCOMPARE(nets, (QStringList{QStringLiteral("ed2k"), QStringLiteral("web"), QStringLiteral("cand:torrent"), QStringLiteral("ed3k")}));
    const QCborMap first = rows.at(0).toMap();
    QCOMPARE(first.value(QStringLiteral("info")).toString(), QStringLiteral("network"));
    QCOMPARE(first.value(QStringLiteral("sources")).toInteger(), 2);
    QCOMPARE(first.value(QStringLiteral("transferring")).toInteger(), 1);
    QCOMPARE(first.value(QStringLiteral("datarate")).toInteger(), 100);
    QCOMPARE(first.value(QStringLiteral("fileDown")).toInteger(), 4096);
    QCOMPARE(rows.at(2).toMap().value(QStringLiteral("sources")).toInteger(), 8);
    QVERIFY(rows.at(2).toMap().value(QStringLiteral("candProven")).toBool());
    QVERIFY(!rows.at(3).toMap().value(QStringLiteral("candProven")).toBool());
}

void tst_DownloadInsight::ed3kIsFirewalledOnlyBehindNatEverywhere()
{
    QVERIFY(ed3kNatFirewalled(false, 0, 2, 0));
    QVERIFY(ed3kNatFirewalled(false, 0, 3, 2));
    QVERIFY(!ed3kNatFirewalled(false, 0, 0, 0));   // nothing known yet
    QVERIFY(!ed3kNatFirewalled(false, 0, 2, 1));   // open over IPv6
    QVERIFY(!ed3kNatFirewalled(false, 1, 2, 0));   // still testing
    QVERIFY(!ed3kNatFirewalled(true, 0, 2, 0));
}

QTEST_GUILESS_MAIN(tst_DownloadInsight)
#include "tst_DownloadInsight.moc"
