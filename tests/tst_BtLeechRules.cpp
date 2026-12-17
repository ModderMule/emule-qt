/// @file tst_BtLeechRules.cpp
/// @brief Who counts as a torrent leecher (#336): the IP list lookup, client rules, and the
/// ledger of sent bytes against reported progress, honest cases first.

#include "session/BtLeechRules.h"

#include <QTest>

using namespace eMule::bt;

namespace {

constexpr qint64 kMiB = 1024 * 1024;
constexpr qint64 kPiece = 4 * kMiB;
constexpr qint64 kSize = 1000 * kMiB;
constexpr qint64 kSec = 1000;

using Cheat = BtProgressLedger::Cheat;

const BtPeerAddress kPeer = mappedV4(0x01020304);

BtPeerAddress v6(std::initializer_list<quint8> head)
{
    BtPeerAddress a{};
    std::ranges::copy(head, a.begin());
    return a;
}

/// A peer that takes 10 MiB a second.
struct Taker {
    BtProgressLedger& ledger;
    quint64 conn;
    qint64 now = 0;
    std::optional<BtProgressLedger::Finding> finding = {};

    /// @p share: reported part of what it has (start + taken)
    void take(qint64 mib, qint64 start, double share)
    {
        for (qint64 got = 0; got < mib && !finding; got += 10) {
            now += kSec;
            finding = ledger.update(kPeer, conn, 10 * kMiB, qint64(double(start + got) * share) * kMiB, now);
        }
    }
};

} // namespace

class tst_BtLeechRules : public QObject {
    Q_OBJECT

private slots:
    void addressSet();
    void networks();
    void clients_data();
    void clients();

    void honestDownload();
    void honestReconnects();
    void honestUsersBehindOneAddress();
    void honestPartialDownloader();
    void lateBitfield();
    void smallTorrentsAreNotChecked();

    void hiddenProgress();
    void hiddenProgressOverReconnects();
    void frozenProgress();
    void coldStartOnBigTorrent();
    void restartedProgress();
    void slowHavesAfterReconnect();
    void slowHavesTakingNothing();
    void nextUserOfTheAddress();
    void thirdUserOfTheAddress();
    void excessiveDownload();
    void startsOverAfterAFinding();
};

void tst_BtLeechRules::addressSet()
{
    QVERIFY(BtAddressSet().isEmpty());
    QVERIFY(!BtAddressSet().contains(kPeer));
    const BtPeerAddress first = v6({0x20, 0x01, 0x0d, 0xb8});
    BtPeerAddress last = first;
    std::fill(last.begin() + 4, last.end(), quint8{0xff});
    // unsorted, overlapping, one inverted
    const BtAddressSet set({{0x05000000, 0x050000FF}, {0x01020300, 0x010203FF}, {0x01020380, 0x01020410}, {9, 3}},
                           {{first, last}});
    QVERIFY(set.contains(mappedV4(0x01020300)));
    QVERIFY(set.contains(mappedV4(0x01020410)));
    QVERIFY(!set.contains(mappedV4(0x010202FF)));
    QVERIFY(!set.contains(mappedV4(0x01020411)));
    QVERIFY(set.contains(mappedV4(0x050000FF)));
    QVERIFY(!set.contains(mappedV4(5)));
    QVERIFY(set.contains(last));
    QVERIFY(!set.contains(v6({0x20, 0x01, 0x0d, 0xb9})));
}

void tst_BtLeechRules::networks()
{
    QCOMPARE(peerNet(kPeer), kPeer);
    const auto a = v6({0x20, 1, 2, 3, 4, 5, 6, 7, 8, 9});
    QCOMPARE(peerNet(a), v6({0x20, 1, 2, 3, 4, 5, 6}));   // /56
    for (const quint32 ip : {0x7F000001u, 0x0A010203u, 0xAC1F0001u, 0xC0A80001u, 0xA9FE0001u})
        QVERIFY(isLocalPeer(mappedV4(ip)));
    for (const quint32 ip : {0x01020304u, 0xAC200001u, 0x64400001u /* carrier NAT */})
        QVERIFY(!isLocalPeer(mappedV4(ip)));
    BtPeerAddress loop{};
    loop[15] = 1;
    QVERIFY(isLocalPeer(loop));
    QVERIFY(isLocalPeer(v6({0xfd})) && isLocalPeer(v6({0xfe, 0x80})));
    QVERIFY(!isLocalPeer(a));
}

void tst_BtLeechRules::clients_data()
{
    QTest::addColumn<QByteArray>("id");
    QTest::addColumn<QString>("name");
    QTest::addColumn<bool>("seeding");
    QTest::addColumn<bool>("leecher");
    const auto row = [](const char* id, const char* name, bool seeding, bool leecher) {
        QTest::addRow("%s %s %d", id, name, int(seeding)) << QByteArray(id).leftJustified(20, 'x') << QString::fromLatin1(name) << seeding << leecher;
    };
    row("-qB5000-", "qBittorrent/5.0.0", true, false);
    row("-TR4060-", "Transmission 4.0.6", true, false);
    row("-eM0130-", "eMuleQt/0.13.0", true, false);
    row("-UT3550-", "", true, false);
    row("-DE2110-", "Deluge 2.1.1", true, false);
    row("-qB33F0-", "qBittorrent/3.3.15", true, true);
    row("-hp0001-", "", true, true);
    row("-XM0001-", "", false, true);
    row("-GT0002-", "xm/torrent", false, true);
    row("-GT0003-", "Taipei-Torrent dev", false, true);
    row("-XL0012-", "Xunlei 0.0.1.2", false, true);
    row("-XL0019-", "Xunlei 0.0.1.9", false, false);   // shares while it downloads
    row("-XL0019-", "Xunlei 0.0.1.9", true, true);
    row("-qB4000-", "Xunlei/0.0.1.2", false, true);
}

void tst_BtLeechRules::clients()
{
    QFETCH(QByteArray, id);
    QFETCH(QString, name);
    QFETCH(bool, seeding);
    QFETCH(bool, leecher);
    QCOMPARE(!leecherClient(id, name, seeding).isEmpty(), leecher);
}

void tst_BtLeechRules::honestDownload()
{
    BtProgressLedger ledger(kSize, kPiece, {});
    Taker t{ledger, 1};
    t.take(1000, 0, 1.0);
    QVERIFY(!t.finding);
}

void tst_BtLeechRules::honestReconnects()
{
    BtProgressLedger ledger(kSize, kPiece, {});
    qint64 now = 0;
    for (int i = 0; i < 10; ++i) {
        // no bitfield at first
        QVERIFY(!ledger.update(kPeer, quint64(i + 1), 0, std::nullopt, now));
        Taker t{ledger, quint64(i + 1), now};
        t.take(100, i * 100, 1.0);
        QVERIFY(!t.finding);
        now = t.now + 100 * kSec;
        ledger.closed(kPeer, quint64(i + 1), now);
    }
}

void tst_BtLeechRules::honestUsersBehindOneAddress()
{
    BtProgressLedger ledger(kSize, kPiece, {});
    // three at once, each takes 600 MiB
    for (qint64 got = 0; got <= 600; got += 10)
        for (quint64 conn = 1; conn <= 3; ++conn)
            QVERIFY(!ledger.update(kPeer, conn, 10 * kMiB, got * kMiB, got * kSec));
    ledger.closed(kPeer, 1, 601 * kSec);
    ledger.closed(kPeer, 2, 602 * kSec);
    // after them a fourth, from nothing: one restart is no proof
    ledger.closed(kPeer, 3, 603 * kSec);
    Taker t{ledger, 4, 700 * kSec};
    t.take(600, 0, 1.0);
    QVERIFY(!t.finding);
}

void tst_BtLeechRules::honestPartialDownloader()
{
    // had 70 % from others, takes the rest here
    BtProgressLedger ledger(kSize, kPiece, {});
    Taker t{ledger, 1};
    t.take(300, 700, 1.0);
    QVERIFY(!t.finding);
}

void tst_BtLeechRules::lateBitfield()
{
    BtProgressLedger ledger(kSize, kPiece, {});
    // 120 MiB within 10 s before any "have": the grace time covers it
    for (int s = 1; s <= 12; ++s)
        QVERIFY(!ledger.update(kPeer, 1, 10 * kMiB, 0, s * kSec));
    QVERIFY(!ledger.update(kPeer, 1, 0, 120 * kMiB, 20 * kSec));
    QVERIFY(!ledger.update(kPeer, 1, 0, 120 * kMiB, 90 * kSec));
}

void tst_BtLeechRules::smallTorrentsAreNotChecked()
{
    BtProgressLedger ledger(40 * kMiB, kPiece, {});
    Taker t{ledger, 1};
    t.take(400, 0, 0.0);
    QVERIFY(!t.finding);
    QCOMPARE(ledger.size(), std::size_t{0});
}

void tst_BtLeechRules::hiddenProgress()
{
    BtProgressLedger ledger(kSize, kPiece, {});
    Taker t{ledger, 1};
    t.take(1000, 0, 0.0);
    QVERIFY(t.finding);
    QCOMPARE(t.finding->kind, Cheat::Gap);
    // 10 % + 30 s at 10 MiB/s
    QVERIFY2(t.finding->sent >= 400 * kMiB && t.finding->sent <= 420 * kMiB, qPrintable(QString::number(t.finding->sent / kMiB)));
}

void tst_BtLeechRules::hiddenProgressOverReconnects()
{
    BtProgressLedger ledger(kSize, kPiece, {});
    qint64 taken = 0;
    qint64 now = 0;
    for (quint64 conn = 1; conn <= 100; ++conn) {
        Taker t{ledger, conn, now};
        t.take(20, 0, 0.0);   // leaves long before it would be noticed
        taken += 20;
        if (t.finding) {
            QCOMPARE(t.finding->kind, Cheat::Gap);
            QVERIFY(taken <= 420);
            return;
        }
        now = t.now + kSec;
        ledger.closed(kPeer, conn, now);
    }
    QFAIL("never found");
}

void tst_BtLeechRules::frozenProgress()
{
    // claims 30 % for good
    BtProgressLedger ledger(kSize, kPiece, {});
    std::optional<BtProgressLedger::Finding> f;
    qint64 now = 0;
    while (!f && now < 200 * kSec) {
        now += kSec;
        f = ledger.update(kPeer, 1, 10 * kMiB, 300 * kMiB, now);
    }
    QVERIFY(f);
    QCOMPARE(f->kind, Cheat::Gap);
    QVERIFY(f->sent <= 720 * kMiB);
}

void tst_BtLeechRules::coldStartOnBigTorrent()
{
    // 100 GiB: 10 % would be 10 GiB; nothing reported after 1 GiB is enough
    BtProgressLedger ledger(100 * 1024 * kMiB, 16 * kMiB, {});
    Taker t{ledger, 1};
    t.take(10'000, 0, 0.0);
    QVERIFY(t.finding);
    QVERIFY(t.finding->sent <= 1400 * kMiB);

    BtProgressLedger fair(100 * 1024 * kMiB, 16 * kMiB, {});
    Taker h{fair, 1};
    h.take(10'000, 0, 0.95);
    QVERIFY(!h.finding);
}

void tst_BtLeechRules::restartedProgress()
{
    // true progress, but wiped again and again
    BtProgressLedger ledger(kSize, kPiece, {});
    qint64 now = 0;
    for (quint64 conn = 1; conn <= 20; ++conn) {
        Taker t{ledger, conn, now};
        t.take(400, 0, 1.0);   // below its old progress for longer than the grace time
        if (t.finding) {
            QCOMPARE(t.finding->kind, Cheat::Rewind);
            QCOMPARE(conn, quint64{3});
            return;
        }
        now = t.now + kSec;
        ledger.closed(kPeer, conn, now);
    }
    QFAIL("never found");
}

void tst_BtLeechRules::slowHavesAfterReconnect()
{
    // no bitfield, what it has comes piece by piece after each handshake: no new start
    BtProgressLedger ledger(kSize, kPiece, {});
    qint64 now = 0;
    qint64 have = 0;
    for (quint64 conn = 1; conn <= 10; ++conn) {
        for (qint64 told = std::min<qint64>(have, 1); told < have; told += 30) {
            now += kSec;
            QVERIFY(!ledger.update(kPeer, conn, 0, told * kMiB, now));
        }
        for (int i = 0; i < 9; ++i) {
            now += kSec;
            have += 10;
            QVERIFY(!ledger.update(kPeer, conn, 10 * kMiB, have * kMiB, now));
        }
        ledger.closed(kPeer, conn, now);
    }
}

void tst_BtLeechRules::slowHavesTakingNothing()
{
    // tells what it has for minutes after each handshake and takes nothing meanwhile
    BtProgressLedger ledger(kSize, kPiece, {});
    qint64 now = 0;
    for (int i = 0; i < 50; ++i)
        QVERIFY(!ledger.update(kPeer, 1, 10 * kMiB, (i + 1) * 10 * kMiB, now += kSec));
    ledger.closed(kPeer, 1, now);
    for (quint64 conn = 2; conn <= 12; ++conn) {
        for (qint64 told = 1; told < 500; told += 5)
            QVERIFY(!ledger.update(kPeer, conn, 0, told * kMiB, now += 2 * kSec));
        QVERIFY(!ledger.update(kPeer, conn, 0, 500 * kMiB, now += kSec));
        ledger.closed(kPeer, conn, now);
    }
}

void tst_BtLeechRules::nextUserOfTheAddress()
{
    // one leaves with a part, the next takes all at 20 MiB/s: past that within the grace time
    for (const qint64 first : {80, 120, 140, 300, 500}) {
        BtProgressLedger ledger(kSize, kPiece, {});
        qint64 now = 0;
        const auto take = [&](quint64 conn, qint64 upTo) {
            for (qint64 have = 20; have <= upTo; have += 20) {
                now += kSec;
                if (ledger.update(kPeer, conn, 20 * kMiB, have * kMiB, now))
                    return false;
            }
            for (int i = 0; i < 60; ++i)
                if (ledger.update(kPeer, conn, 0, upTo * kMiB, now += kSec))
                    return false;
            ledger.closed(kPeer, conn, now);
            return true;
        };
        QVERIFY(take(1, first));
        QVERIFY(take(2, 1000));
    }
}

void tst_BtLeechRules::thirdUserOfTheAddress()
{
    // the second has told little yet when a third comes; both leave early, the first one's 300 MiB still count
    BtProgressLedger ledger(kSize, kPiece, {});
    qint64 now = 0;
    for (qint64 have = 10; have <= 300; have += 10)
        QVERIFY(!ledger.update(kPeer, 1, 10 * kMiB, have * kMiB, now += kSec));
    ledger.closed(kPeer, 1, now);
    QVERIFY(!ledger.update(kPeer, 2, 1 * kMiB, 0, now += kSec));
    QVERIFY(!ledger.update(kPeer, 3, 1 * kMiB, 0, now += kSec));
    ledger.closed(kPeer, 2, now);
    ledger.closed(kPeer, 3, now);
    for (int i = 0; i < 60; ++i)
        QVERIFY(!ledger.update(kPeer, 4, 1 * kMiB, i * kMiB, now += kSec));
}

void tst_BtLeechRules::excessiveDownload()
{
    // reports everything and takes it again: the gap rule, as no peer takes more than it has
    BtProgressLedger ledger(kSize, kPiece, {});
    std::optional<BtProgressLedger::Finding> f;
    qint64 now = 0;
    while (!f && now < 400 * kSec) {
        now += kSec;
        f = ledger.update(kPeer, 1, 10 * kMiB, kSize, now);
    }
    QVERIFY(f);
    QCOMPARE(f->kind, Cheat::Gap);

    // 100 MiB/s: past 1.5 times within the grace time
    BtProgressLedger fast(kSize, kPiece, {});
    f.reset();
    for (now = 0; !f && now < 60 * kSec; now += kSec)
        f = fast.update(kPeer, 1, 100 * kMiB, kSize, now);
    QVERIFY(f);
    QCOMPARE(f->kind, Cheat::Excess);
    QVERIFY(f->sent > 1500 * kMiB && f->sent <= 1700 * kMiB);
}

void tst_BtLeechRules::startsOverAfterAFinding()
{
    BtProgressLedger ledger(kSize, kPiece, {});
    Taker t{ledger, 1};
    t.take(1000, 0, 0.0);
    QVERIFY(t.finding);
    QCOMPARE(ledger.size(), std::size_t{0});
    QVERIFY(!ledger.update(kPeer, 1, 10 * kMiB, 0, t.now + 100 * kSec));
}

QTEST_GUILESS_MAIN(tst_BtLeechRules)
#include "tst_BtLeechRules.moc"
