/// @file tst_PortTestReport.cpp
/// @brief The port test message (PortTest::NetworkTest::reportText): peer proof overrides a
///        lost test packet, the proof names its source, lost packets are said plainly (#216).
///        The summary over all tested networks and its window (#377).

#include "dialogs/PortTest.h"

#include <QHostAddress>
#include <QLabel>
#include <QTabWidget>
#include <QTest>

using namespace eMule;
using eMule::PortTest::Answer;
using eMule::PortTest::Network;
using eMule::PortTest::NetworkTest;
using eMule::PortTest::Verdict;

namespace {

QCborMap udpTarget(int family, const QString& ip, const QString& reason, int packets)
{
    return QCborMap{
        {QStringLiteral("family"), family},
        {QStringLiteral("ip"), ip},
        {QStringLiteral("udp"), QCborMap{{QStringLiteral("open"), reason == QLatin1String("open")},
                                         {QStringLiteral("reason"), reason},
                                         {QStringLiteral("packets"), packets}}},
    };
}

QCborMap withPeer(QCborMap t, const QString& address, bool same, const QString& key, QLatin1StringView source)
{
    t.insert(QStringLiteral("peerAddress"), address);
    t.insert(QStringLiteral("peerSame"), same);
    t.insert(key, QString(source));
    return t;
}

QCborMap ed3kResult(const QCborArray& targets)
{
    return QCborMap{{QStringLiteral("network"), 2}, {QStringLiteral("udpPort"), 11719},
                    {QStringLiteral("targets"), targets}};
}

QCborMap entry(const QString& reason)
{
    return {{QStringLiteral("open"), reason == QLatin1String("open")}, {QStringLiteral("reason"), reason}};
}

QCborMap target(int family, const QString& tcp, const QString& udp)
{
    return {{QStringLiteral("family"), family},
            {QStringLiteral("ip"), family == 6 ? QStringLiteral("2001:db8::5") : QStringLiteral("198.51.100.7")},
            {QStringLiteral("tcp"), entry(tcp)},
            {QStringLiteral("udp"), entry(udp)}};
}

Answer answer(Network network, const QCborArray& targets)
{
    return {.network = network, .ok = true,
            .result = {{QStringLiteral("network"), int(network)}, {QStringLiteral("tcpPort"), 5662},
                       {QStringLiteral("udpPort"), 5672}, {QStringLiteral("targets"), targets}},
            .detail = {}};
}

Answer failed(Network network, PortTestApi::Failure failure)
{
    return {.network = network, .result = {}, .failure = int(failure), .detail = {}};
}

} // namespace

class tst_PortTestReport : public QObject {
    Q_OBJECT

private slots:
    void ed3kLostButProven();
    void ed3kNotArrived();
    void ed3kOtherRouteNotProven();
    void ed2kKadAndServerProof();
    void boundInterfaceNote();
    void ipFilterNotes();
    void listenAddresses();
    void networksOfARun();
    void verdicts();
    void untestedIsNotClosed();
    void mappedPorts();
    void resultWindow();
};

void tst_PortTestReport::ed3kLostButProven()
{
    const QCborArray targets{
        withPeer(udpTarget(4, QStringLiteral("198.51.100.7"), QStringLiteral("filtered"), 6),
                 QStringLiteral("198.51.100.7:11719"), true, QStringLiteral("peerUdp"), PortTestApi::kProofEd3k),
        udpTarget(6, QStringLiteral("2001:db8::5"), QStringLiteral("open"), 3),
    };
    bool all = false;
    const QString text = NetworkTest::reportText(ed3kResult(targets), &all);
    QVERIFY(all);
    QVERIFY(text.contains(QStringLiteral("UDP is reachable.")));
    QVERIFY(text.contains(QStringLiteral("did not arrive, but peers prove the port open")));
    QVERIFY(text.contains(QStringLiteral("other ed3k nodes reach this node at 198.51.100.7:11719")));
    QVERIFY(text.contains(QStringLiteral("None of the 6 test packet(s)")));
    QVERIFY(!text.contains(QStringLiteral("eD2K clients")));
}

void tst_PortTestReport::ed3kNotArrived()
{
    bool all = true;
    const QString text = NetworkTest::reportText(
        ed3kResult({udpTarget(4, QStringLiteral("198.51.100.7"), QStringLiteral("filtered"), 3)}), &all);
    QVERIFY(!all);
    QVERIFY(text.contains(QStringLiteral("UDP is not reachable")));
    QVERIFY(text.contains(QStringLiteral("The website's test packets did not arrive.")));
    QVERIFY(text.contains(QStringLiteral("none of the 3 test packet(s) arrived")));
}

void tst_PortTestReport::ed3kOtherRouteNotProven()
{
    // a VPN exit was tested, peers reach another address: no proof for the tested one
    const QCborArray targets{
        withPeer(udpTarget(4, QStringLiteral("203.0.113.9"), QStringLiteral("filtered"), 3),
                 QStringLiteral("198.51.100.7:11719"), false, QStringLiteral("peerUdp"), PortTestApi::kProofEd3k),
    };
    bool all = true;
    const QString text = NetworkTest::reportText(ed3kResult(targets), &all);
    QVERIFY(!all);
    QVERIFY(text.contains(QStringLiteral("not at the tested address")));
    QVERIFY(!text.contains(QStringLiteral("peers prove the port open")));
}

void tst_PortTestReport::ed2kKadAndServerProof()
{
    QCborMap t{
        {QStringLiteral("family"), 4},
        {QStringLiteral("ip"), QStringLiteral("198.51.100.7")},
        {QStringLiteral("tcp"), QCborMap{{QStringLiteral("open"), false}, {QStringLiteral("reason"), QStringLiteral("filtered")}}},
        {QStringLiteral("udp"), QCborMap{{QStringLiteral("open"), false}, {QStringLiteral("reason"), QStringLiteral("filtered")}}},
        {QStringLiteral("peerAddress"), QStringLiteral("198.51.100.7")},
        {QStringLiteral("peerSame"), true},
        {QStringLiteral("peerTcp"), QString(PortTestApi::kProofServer)},
        {QStringLiteral("peerUdp"), QString(PortTestApi::kProofKad)},
    };
    const QCborMap result{{QStringLiteral("network"), 3}, {QStringLiteral("tcpPort"), 4662},
                          {QStringLiteral("udpPort"), 4672}, {QStringLiteral("targets"), QCborArray{t}}};
    bool all = false;
    const QString text = NetworkTest::reportText(result, &all);
    QVERIFY(all);
    QVERIFY(text.contains(QStringLiteral("the eD2K server gave a High ID at 198.51.100.7")));
    QVERIFY(text.contains(QStringLiteral("eD2K clients reach this UDP port at 198.51.100.7")));
    QVERIFY(!text.contains(QStringLiteral("ed3k nodes")));

    // Kad proves nothing about TCP
    t.remove(QStringLiteral("peerTcp"));
    const QCborMap noServer{{QStringLiteral("network"), 3}, {QStringLiteral("tcpPort"), 4662},
                            {QStringLiteral("udpPort"), 4672}, {QStringLiteral("targets"), QCborArray{t}}};
    (void)NetworkTest::reportText(noServer, &all);
    QVERIFY(!all);
}

void tst_PortTestReport::boundInterfaceNote()
{
    // #246: interface without IPv6, only IPv4 tested and said why
    QCborMap result = ed3kResult(QCborArray{udpTarget(4, QStringLiteral("203.0.113.9"), QStringLiteral("open"), 3)});
    QVERIFY(!NetworkTest::reportText(result).contains(QStringLiteral("Only IPv4")));
    result.insert(QStringLiteral("families"), PortTestApi::kSeenIPv4);
    result.insert(QStringLiteral("bindInterface"), QStringLiteral("utun5"));
    bool all = false;
    const QString text = NetworkTest::reportText(result, &all);
    QVERIFY(all);
    QVERIFY(text.contains(QStringLiteral("Only IPv4 was tested: the network interface utun5")));
}

void tst_PortTestReport::ipFilterNotes()
{
    // #266: the core dropped the test link, its IP filter rejected the test server
    const QCborMap t{
        {QStringLiteral("family"), 4},
        {QStringLiteral("ip"), QStringLiteral("198.51.100.7")},
        {QStringLiteral("tcp"), QCborMap{{QStringLiteral("open"), false}, {QStringLiteral("reason"), QString(PortTestApi::kReasonDropped)}}},
    };
    QCborMap result{{QStringLiteral("network"), 3}, {QStringLiteral("tcpPort"), 24662},
                    {QStringLiteral("udpPort"), 0}, {QStringLiteral("targets"), QCborArray{t}}};
    const QCborArray hits{QCborMap{{QStringLiteral("address"), QStringLiteral("192.0.2.80")},
                                   {QStringLiteral("description"), QStringLiteral("Cloud | hosting")},
                                   {QStringLiteral("tcp"), true}}};
    result.insert(QStringLiteral("filterHits"), hits);
    bool all = true;
    QString text = NetworkTest::reportText(result, &all);
    QVERIFY(!all);
    QVERIFY(text.contains(QStringLiteral("closed the connection at once")));
    QVERIFY(text.contains(QStringLiteral("Your IP filter rejected 192.0.2.80 (Cloud | hosting) during the test")));

    // let through: passed, and said so
    QCborMap open = t;
    open.insert(QStringLiteral("tcp"), QCborMap{{QStringLiteral("open"), true}, {QStringLiteral("reason"), QStringLiteral("open")}});
    result.insert(QStringLiteral("targets"), QCborArray{open});
    result.insert(QStringLiteral("serverFiltered"), hits);
    text = NetworkTest::reportText(result, &all);
    QVERIFY(all);
    QVERIFY(!text.contains(QStringLiteral("during the test")));   // hits only matter on a failure
    QVERIFY(text.contains(QStringLiteral("Your IP filter blocks the test server 192.0.2.80 (Cloud | hosting)")));
}

// #340: what the core listens on, shown with every result and error
void tst_PortTestReport::listenAddresses()
{
    using PortTestApi::listener;
    QVERIFY(NetworkTest::listenText({}).isEmpty());   // an older core
    QVERIFY(NetworkTest::listenText({{QStringLiteral("listeners"), QCborArray{}}}).contains(QStringLiteral("not listening")));

    // eD2K on the wildcard
    QCborMap ed2k{{QStringLiteral("listeners"),
                   QCborArray{listener(QHostAddress(QHostAddress::Any), 5662, true),
                              listener(QHostAddress(QHostAddress::Any), 5672, false)}}};
    QString text = NetworkTest::listenText(ed2k);
    QVERIFY(text.contains(QStringLiteral("TCP: port 5662 on all addresses")));
    QVERIFY(text.contains(QStringLiteral("UDP: port 5672 on all addresses")));

    // BitTorrent: the port is taken on the IPv4 address; loopback is left out
    const QCborArray bt{listener(QHostAddress(QStringLiteral("127.0.0.1")), 41246, true),
                        listener(QHostAddress(QStringLiteral("192.168.1.5")), 41247, true),
                        listener(QHostAddress(QStringLiteral("192.168.1.5")), 41247, false),
                        listener(QHostAddress(QStringLiteral("2001:db8::5")), 41246, true)};
    QCborMap result{{QStringLiteral("network"), 1}, {QStringLiteral("udpPort"), 41247},
                    {QStringLiteral("configuredPort"), 41246}, {QStringLiteral("targets"), QCborArray{}},
                    {QStringLiteral("listeners"), PortTestApi::shownListeners(bt)}};
    text = NetworkTest::reportText(result);
    QVERIFY(text.contains(QStringLiteral("TCP: 192.168.1.5:41247, [2001:db8::5]:41246")));
    QVERIFY(text.contains(QStringLiteral("UDP: 192.168.1.5:41247")));
    QVERIFY(text.contains(QStringLiteral("Port 41246 from Options is used by another program on 192.168.1.5,")));
    result.insert(QStringLiteral("configuredPort"), 0);   // random port: nothing moved
    QVERIFY(!NetworkTest::reportText(result).contains(QStringLiteral("from Options")));
    // only loopback: shown after all
    QCOMPARE(PortTestApi::shownListeners({bt.at(0)}).size(), 1);
}

// the clicked page's network first, then the other enabled ones, none twice
void tst_PortTestReport::networksOfARun()
{
    using PortTest::networksToTest;
    QCOMPARE(networksToTest(Network::BitTorrent, true, true, true),
             (QList{Network::BitTorrent, Network::Ed2k, Network::Ed3k}));
    QCOMPARE(networksToTest(Network::Ed2k, true, false, true), (QList{Network::Ed2k, Network::BitTorrent}));
    QCOMPARE(networksToTest(Network::Ed3k, false, false, false), QList{Network::Ed3k});
}

void tst_PortTestReport::verdicts()
{
    const QString open = QStringLiteral("open");
    const QString filtered = QStringLiteral("filtered");
    const Answer good = answer(Network::Ed2k, {target(4, open, open)});
    QCOMPARE(NetworkTest::verdictOf(good), Verdict::Reachable);
    QCOMPARE(NetworkTest::summaryText(good), QStringLiteral("Reachable"));
    QCOMPARE(NetworkTest::portsText(good), QStringLiteral("TCP 5662, UDP 5672"));
    QCOMPARE(NetworkTest::headline({good}), QStringLiteral("All ports are reachable from the internet."));

    const Answer partly = answer(Network::BitTorrent, {target(4, open, filtered), target(6, open, open)});
    QCOMPARE(NetworkTest::verdictOf(partly), Verdict::Partly);
    QVERIFY(NetworkTest::summaryText(partly).endsWith(QStringLiteral(": UDP (IPv4)")));
    QCOMPARE(NetworkTest::headline({good, partly}), QStringLiteral("Some ports are not reachable from the internet."));

    // eD2K: UDP is skipped once TCP failed
    const Answer bad = answer(Network::Ed2k, {target(4, filtered, QStringLiteral("udp_skipped"))});
    QCOMPARE(NetworkTest::verdictOf(bad), Verdict::NotReachable);

    QCOMPARE(NetworkTest::verdictOf(failed(Network::BitTorrent, PortTestApi::Failure::BtNotRunning)), Verdict::NotTested);
    QCOMPARE(NetworkTest::verdictOf(failed(Network::BitTorrent, PortTestApi::Failure::BtNotListening)), Verdict::NotReachable);
}

// three networks use up the website's limit for supplied addresses: the next run is refused
void tst_PortTestReport::untestedIsNotClosed()
{
    const QString open = QStringLiteral("open");
    const QString limited = QStringLiteral("rate_limited");
    const Answer none = answer(Network::Ed2k, {target(4, limited, limited)});
    QCOMPARE(NetworkTest::verdictOf(none), Verdict::NotTested);
    QCOMPARE(NetworkTest::headline({none}), QStringLiteral("The ports could not be tested."));
    QVERIFY(NetworkTest::detailText(none).contains(QStringLiteral("does not mean that they are closed")));
    QVERIFY(!NetworkTest::detailText(none).contains(QStringLiteral("Low ID")));

    const Answer half = answer(Network::Ed2k, {target(4, open, open), target(6, limited, limited)});
    QCOMPARE(NetworkTest::verdictOf(half), Verdict::Reachable);
    QVERIFY(NetworkTest::summaryText(half).contains(QStringLiteral("not tested: TCP (IPv6), UDP (IPv6)")));
    QVERIFY(NetworkTest::headline({half}).contains(QStringLiteral("not everything could be tested")));
    QVERIFY(!NetworkTest::detailText(half).contains(QStringLiteral("one address family only")));
}

// ports opened by UPnP etc. are named, apart from the verdict
void tst_PortTestReport::mappedPorts()
{
    const auto mapped = [](int port, int internal, bool tcp, int family) {
        return QCborMap{{QStringLiteral("port"), port}, {QStringLiteral("internalPort"), internal},
                        {QStringLiteral("tcp"), tcp}, {QStringLiteral("family"), family},
                        {QStringLiteral("method"), QStringLiteral("UPnP")}};
    };
    Answer a = answer(Network::Ed2k, {target(4, QStringLiteral("filtered"), QStringLiteral("udp_skipped"))});
    QVERIFY(NetworkTest::mappedText(a).isEmpty());
    {
        PortTestDialog none({a});
        QVERIFY(!none.findChild<QLabel*>(QStringLiteral("portTestMapped")));
    }

    a.result.insert(QStringLiteral("mapped"),
                    QCborArray{mapped(5662, 5662, true, 4), mapped(5662, 5662, true, 6), mapped(40001, 5672, false, 4)});
    QCOMPARE(NetworkTest::mappedText(a),
             QStringLiteral("TCP 5662 (IPv4, IPv6), UDP 40001 \u2192 5672 (IPv4) via UPnP"));
    QCOMPARE(NetworkTest::verdictOf(a), Verdict::NotReachable);   // opened is not reachable

    Answer off = failed(Network::Ed3k, PortTestApi::Failure::NoAnswer);   // named without a test result too
    off.result.insert(QStringLiteral("mapped"), QCborArray{mapped(11719, 11719, false, 4)});
    PortTestDialog dialog({a, off});
    const auto* label = dialog.findChild<QLabel*>(QStringLiteral("portTestMapped"));
    QVERIFY(label);
    QVERIFY(label->text().contains(QStringLiteral("\neD2K / Kad: TCP 5662")));
    QVERIFY(label->text().endsWith(QStringLiteral("\ned3k: UDP 11719 (IPv4) via UPnP")));
    dialog.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dialog));
    if (const QString path = qEnvironmentVariable("PORTTEST_MAPPED_SCREENSHOT"); !path.isEmpty())
        QVERIFY(dialog.grab().save(path));
}

void tst_PortTestReport::resultWindow()
{
    const QString open = QStringLiteral("open");
    PortTestDialog dialog({answer(Network::Ed2k, {target(4, open, open)}),
                           failed(Network::Ed3k, PortTestApi::Failure::Ed3kNotRunning),
                           answer(Network::BitTorrent, {target(4, open, QStringLiteral("filtered"))})});
    dialog.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dialog));

    auto* tabs = dialog.findChild<QTabWidget*>(QStringLiteral("portTestDetails"));
    QVERIFY(tabs);
    QCOMPARE(tabs->count(), 3);
    for (int i = 0; i < tabs->count(); ++i)
        QVERIFY(!tabs->tabIcon(i).isNull());
    QCOMPARE(tabs->currentIndex(), 2);   // opens on the problem
    QCOMPARE(dialog.findChildren<QLabel*>(QStringLiteral("portTestSummary")).size(), 3);
    if (const QString path = qEnvironmentVariable("PORTTEST_SCREENSHOT"); !path.isEmpty())
        QVERIFY(dialog.grab().save(path));
}

QTEST_MAIN(tst_PortTestReport)
#include "tst_PortTestReport.moc"
