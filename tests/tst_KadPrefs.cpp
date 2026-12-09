/// @file tst_KadPrefs.cpp
/// @brief Tests for KadPrefs — Kademlia runtime preferences.

#include "TestHelpers.h"

#include "kademlia/KadPrefs.h"
#include "kademlia/KadDefines.h"
#include "kademlia/KadUInt128.h"
#include "prefs/Preferences.h"
#include "utils/OtherFunctions.h"
#include "utils/Opcodes.h"

#include <QTest>

#include <cstring>

using namespace eMule;
using namespace eMule::kad;
using namespace eMule::testing;

class tst_KadPrefs : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();

    void construction_generatesRandomKadId();
    void readFile_regeneratesZeroKadId();
    void readFile_regeneratesOnTruncatedFile();
    void construction_clientHashFromUserHash();
    void persistRoundTrip();
    void reportIPAddress_needsTwoNodes();
    void savedIP_unconfirmedUntilReported();
    void firewalled_counterBehavior();
    void firewalled_recheckPreservesLastState();
    void firewalled_recheckAfterAFailedCycleStaysFirewalled();
    void recheckSettled_waitsForLateAcks();
    void findBuddy_oneShotFlag();
    void setKademliaFiles_minimumAverage();
    void setExternKadPort_consensusCheck();
    void getUDPVerifyKey_nonZero();
    void getUDPVerifyKey_deterministic();
    void statsFirewalledRatio_withSamples();
    void statsFirewalledRatio_belowMinSample();
    void statsFirewalledRatio_noData();
};

void tst_KadPrefs::initTestCase()
{
    // Ensure thePrefs has a user hash and kadUDPKey
    TempDir tmp;
    thePrefs.load(tmp.filePath(QStringLiteral("prefs_init.yaml")));
}

// ---------------------------------------------------------------------------
// Identity
// ---------------------------------------------------------------------------

void tst_KadPrefs::construction_generatesRandomKadId()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    UInt128 zero(uint32{0});
    QVERIFY(prefs.kadId() != zero);
}

void tst_KadPrefs::construction_clientHashFromUserHash()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    // clientHash should be derived from thePrefs.userHash()
    auto userHash = thePrefs.userHash();
    UInt128 expected(userHash.data());
    QCOMPARE(prefs.clientHash(), expected);
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

void tst_KadPrefs::persistRoundTrip()
{
    TempDir tmp;
    UInt128 savedId;

    // Create and destroy to trigger writeFile
    {
        KadPrefs p1(tmp.path());
        p1.setIPAddress(0x0A000101);
        savedId = p1.kadId();
    }

    // Reload
    KadPrefs p2(tmp.path());

    QCOMPARE(p2.kadId(), savedId);
    QCOMPARE(p2.ipAddress(), uint32{0x0A000101});
}

// ---------------------------------------------------------------------------
// IP two-step verification
// ---------------------------------------------------------------------------

void tst_KadPrefs::reportIPAddress_needsTwoNodes()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    constexpr uint32 kIp = 0x50010203, kOther = 0x50040506;   // 80.x: public
    constexpr uint32 kNodeA = 0x51000001, kNodeB = 0x52000001, kNodeC = 0x53000001;

    // Nothing from one node, however often it says so. MFC took the very first one.
    QVERIFY(prefs.reportIPAddress(kIp, kNodeA));
    QVERIFY(prefs.reportIPAddress(kIp, kNodeA));
    QCOMPARE(prefs.ipAddress(), uint32{0});
    QVERIFY(prefs.reportIPAddress(kIp, kNodeB));
    QCOMPARE(prefs.ipAddress(), kIp);

    // A lone other claim changes nothing, and an answer for ours drops it
    QVERIFY(prefs.reportIPAddress(kOther, kNodeC));
    QVERIFY(prefs.reportIPAddress(kOther, kNodeC));
    QCOMPARE(prefs.ipAddress(), kIp);
    QVERIFY(prefs.reportIPAddress(kIp, kNodeA));
    QVERIFY(prefs.reportIPAddress(kOther, kNodeA));
    QCOMPARE(prefs.ipAddress(), kIp);

    // A real change: two nodes
    QVERIFY(prefs.reportIPAddress(kOther, kNodeB));
    QCOMPARE(prefs.ipAddress(), kOther);

    // No address we could have: 0, loopback, LAN, multicast
    for (const uint32 bad : {0u, 0x7F000001u, 0x0A000001u, 0xC0A80001u, 0xE0000001u}) {
        QVERIFY(!prefs.reportIPAddress(bad, kNodeA));
        QVERIFY(!prefs.reportIPAddress(bad, kNodeB));
        QCOMPARE(prefs.ipAddress(), kOther);
    }
}

// ---------------------------------------------------------------------------
// Firewall
// ---------------------------------------------------------------------------

// the IP of the last run is no key IP until a node of this session reports it (#314)
void tst_KadPrefs::savedIP_unconfirmedUntilReported()
{
    TempDir tmp;
    constexpr uint32 kSaved = 0x50010203, kNew = 0x50040506, kNodeA = 0x51000001, kNodeB = 0x51000002;
    {
        KadPrefs p1(tmp.path());
        p1.setIPAddress(kSaved);
        QCOMPARE(p1.confirmedIPAddress(), kSaved);
    }
    {
        KadPrefs p2(tmp.path());
        QCOMPARE(p2.ipAddress(), kSaved);
        QCOMPARE(p2.confirmedIPAddress(), uint32{0});
        QVERIFY(p2.reportIPAddress(kSaved, kNodeA));
        QCOMPARE(p2.confirmedIPAddress(), kSaved);
    }
    {
        // moved network: stays unconfirmed until two nodes agree on the new one
        KadPrefs p3(tmp.path());
        QVERIFY(p3.reportIPAddress(kNew, kNodeA));
        QCOMPARE(p3.confirmedIPAddress(), uint32{0});
        QVERIFY(p3.reportIPAddress(kNew, kNodeB));
        QCOMPARE(p3.confirmedIPAddress(), kNew);
    }
}

void tst_KadPrefs::firewalled_counterBehavior()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    // Initial state: recheckIP is true (counter < KADEMLIAFIREWALLCHECKS)
    // So firewalled() should return true (assume firewalled during recheck)
    QVERIFY(prefs.firewalled());

    // Increment firewall checks: each incRecheckIP() + incFirewalled() combo
    // After 2 incFirewalled(), firewalled() returns false
    prefs.incFirewalled();
    QVERIFY(prefs.firewalled()); // counter = 1, still < 2
    prefs.incFirewalled();
    QVERIFY(!prefs.firewalled()); // counter = 2, >= 2 → not firewalled
}

void tst_KadPrefs::firewalled_recheckAfterAFailedCycleStaysFirewalled()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    // cycle 1 ends open
    prefs.incFirewalled();
    prefs.incFirewalled();
    prefs.setRecheckIP();
    QVERIFY(!prefs.firewalled());

    // cycle 2 ends with no confirmation: firewalled
    for (uint32 i = 0; i < KADEMLIAFIREWALLCHECKS; ++i)
        prefs.incRecheckIP();
    QVERIFY(prefs.firewalled());

    // the next recheck must not report open again while it runs
    prefs.setRecheckIP();
    QVERIFY(prefs.firewalled());
}

void tst_KadPrefs::firewalled_recheckPreservesLastState()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    // Get past the initial firewalled state
    prefs.incFirewalled();
    prefs.incFirewalled();
    QVERIFY(!prefs.firewalled()); // not firewalled

    // setFirewalled() snapshots current state (not firewalled → false) and resets counter
    prefs.setFirewalled();
    // During recheck, returns last saved state (was not firewalled → false)
    QVERIFY(!prefs.firewalled());

    // Complete enough recheck IPs to exit recheck mode
    for (uint32 i = 0; i < KADEMLIAFIREWALLCHECKS; ++i)
        prefs.incRecheckIP();

    // Done rechecking with 0 confirmations (counter < 2) → firewalled
    QVERIFY(prefs.firewalled());
}

void tst_KadPrefs::recheckSettled_waitsForLateAcks()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());
    const time_t t0 = 1'000'000;

    // still rechecking: never settled
    for (uint32 i = 0; i + 1 < KADEMLIAFIREWALLCHECKS; ++i)
        prefs.incRecheckIP(t0);
    QVERIFY(!prefs.recheckSettled(90, t0 + 1000));

    // last response in: firewalled for now, the acks are still due
    prefs.incRecheckIP(t0);
    QVERIFY(prefs.firewalled());
    QVERIFY(!prefs.recheckSettled(90, t0 + 30));
    QVERIFY(prefs.recheckSettled(90, t0 + 90));

    // late responses past the 4th do not move the end of the check
    prefs.incRecheckIP(t0 + 80);
    QVERIFY(prefs.recheckSettled(90, t0 + 90));

    // a new recheck is unsettled again
    prefs.setRecheckIP();
    QVERIFY(!prefs.recheckSettled(90, t0 + 10'000));
}

// ---------------------------------------------------------------------------
// Find buddy
// ---------------------------------------------------------------------------

void tst_KadPrefs::findBuddy_oneShotFlag()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    prefs.setFindBuddy(true);
    QVERIFY(prefs.findBuddy());  // first call returns true
    QVERIFY(!prefs.findBuddy()); // second call returns false (one-shot)
}

// ---------------------------------------------------------------------------
// Kademlia files
// ---------------------------------------------------------------------------

void tst_KadPrefs::setKademliaFiles_minimumAverage()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    prefs.setKademliaUsers(100);

    // avg < 108 → uses 108
    prefs.setKademliaFiles(50);
    QCOMPARE(prefs.kademliaFiles(), uint32{108 * 100});

    // avg >= 108 → uses actual avg
    prefs.setKademliaFiles(200);
    QCOMPARE(prefs.kademliaFiles(), uint32{200 * 100});
}

// ---------------------------------------------------------------------------
// External port consensus
// ---------------------------------------------------------------------------

void tst_KadPrefs::setExternKadPort_consensusCheck()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    // 2 of 3 must agree
    prefs.setExternKadPort(5000, 0x01010101);
    QCOMPARE(prefs.externalKadPort(), uint16{0}); // not enough votes

    prefs.setExternKadPort(5000, 0x02020202);
    QCOMPARE(prefs.externalKadPort(), uint16{5000}); // 2 of 2 agree → set

    // Agreement ends the lookup, though only two nodes were asked (MFC pads the list).
    QVERIFY(!prefs.findExternKadPort(false));

    // Different port from a third IP should not change it
    prefs.setExternKadPort(6000, 0x03030303);
    QCOMPARE(prefs.externalKadPort(), uint16{5000}); // still 5000

    // One answer per IP: a node cannot outvote itself.
    QVERIFY(prefs.findExternKadPort(true));
    prefs.setExternKadPort(5000, 0x01010101);
    prefs.setExternKadPort(6000, 0x01010101);   // ignored
    prefs.setExternKadPort(6000, 0x02020202);
    QVERIFY(prefs.findExternKadPort(false));    // 5000 vs 6000: no agreement yet
    prefs.setExternKadPort(5000, 0x03030303);
    QCOMPARE(prefs.externalKadPort(), uint16{5000});

    // Three different answers: unreliable, no external port.
    QVERIFY(prefs.findExternKadPort(true));
    prefs.setExternKadPort(7001, 0x01010101);
    prefs.setExternKadPort(7002, 0x02020202);
    prefs.setExternKadPort(7003, 0x03030303);
    QVERIFY(!prefs.findExternKadPort(false));
    QCOMPARE(prefs.externalKadPort(), uint16{0});
}

// ---------------------------------------------------------------------------
// UDP verify key
// ---------------------------------------------------------------------------

void tst_KadPrefs::getUDPVerifyKey_nonZero()
{
    uint32 key = KadPrefs::getUDPVerifyKey(0x0A000001);
    QVERIFY(key != 0);
}

void tst_KadPrefs::getUDPVerifyKey_deterministic()
{
    uint32 key1 = KadPrefs::getUDPVerifyKey(0x0A000001);
    uint32 key2 = KadPrefs::getUDPVerifyKey(0x0A000001);
    QCOMPARE(key1, key2);

    // Different target IP → likely different key
    uint32 key3 = KadPrefs::getUDPVerifyKey(0x0B000001);
    QVERIFY(key1 != key3);
}

// ---------------------------------------------------------------------------
// Firewall stats
// ---------------------------------------------------------------------------

void tst_KadPrefs::statsFirewalledRatio_withSamples()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    // The ratio needs a minimum sample of open nodes (>10) before it is trusted.
    for (int i = 0; i < 3; ++i)
        prefs.statsIncUDPFirewalledNodes(true);   // firewalled
    for (int i = 0; i < 12; ++i)
        prefs.statsIncUDPFirewalledNodes(false);  // open

    // 3 firewalled out of 15 total.
    float ratio = prefs.statsGetFirewalledRatio(true);
    QVERIFY(qFuzzyCompare(ratio, 3.0f / 15.0f));
}

void tst_KadPrefs::statsFirewalledRatio_belowMinSample()
{
    // Fewer than 11 open nodes: the ratio is just noise and must read 0.
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    prefs.statsIncUDPFirewalledNodes(true);
    prefs.statsIncUDPFirewalledNodes(true);
    prefs.statsIncUDPFirewalledNodes(false); // only 1 open node

    QCOMPARE(prefs.statsGetFirewalledRatio(true), 0.0f);
}

void tst_KadPrefs::statsFirewalledRatio_noData()
{
    TempDir tmp;
    KadPrefs prefs(tmp.path());

    QCOMPARE(prefs.statsGetFirewalledRatio(true), 0.0f);
    QCOMPARE(prefs.statsGetFirewalledRatio(false), 0.0f);
}

// ---------------------------------------------------------------------------
// KadID sanitization on load
//
// readFile() zeroes m_clientId before reading into it, discarding the random ID
// the constructor generated. Every path out of it must therefore leave a valid
// ID behind — running with KadID 0 would put us at a fixed, predictable point in
// the keyspace where anyone could target us.
// ---------------------------------------------------------------------------

namespace {
/// Write a preferencesKad.dat whose KadID field is all zeroes.
/// Layout: uint32 IP | uint16 reserved | 16-byte KadID | uint8 tagCount.
void writeZeroKadIdFile(const QString& configDir)
{
    QFile f(configDir + QStringLiteral("/preferencesKad.dat"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    QDataStream out(&f);
    out.setByteOrder(QDataStream::LittleEndian);
    out << uint32{0x0A000101} << uint16{0};
    const QByteArray zeroId(16, '\0');
    out.writeRawData(zeroId.constData(), 16);
    out << uint8{0};
}
} // namespace

void tst_KadPrefs::readFile_regeneratesZeroKadId()
{
    TempDir tmp;
    writeZeroKadIdFile(tmp.path());

    KadPrefs p(tmp.path());
    // Proves the file was actually parsed — otherwise the assertion below would
    // pass vacuously on the constructor's own random ID.
    QCOMPARE(p.ipAddress(), uint32{0x0A000101});
    QVERIFY2(p.kadId() != uint32{0},
             "an all-zero stored KadID must be replaced, not adopted");
}

void tst_KadPrefs::readFile_regeneratesOnTruncatedFile()
{
    // A file long enough to pass the size check but truncated mid-KadID takes
    // the short-read branch, which returns *after* m_clientId was already
    // zeroed — a second route to the same bad state.
    TempDir tmp;
    {
        QFile f(tmp.path() + QStringLiteral("/preferencesKad.dat"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        QDataStream out(&f);
        out.setByteOrder(QDataStream::LittleEndian);
        out << uint32{0x0A000101} << uint16{0};
        const QByteArray partial(10, '\x42'); // 10 of the 16 KadID bytes
        out.writeRawData(partial.constData(), partial.size());
        const QByteArray pad(7, '\0');        // pad past the 23-byte size gate
        out.writeRawData(pad.constData(), pad.size());
    }

    KadPrefs p(tmp.path());
    QVERIFY2(p.kadId() != uint32{0},
             "a truncated KadID read must regenerate, not leave the ID zero");
}

QTEST_MAIN(tst_KadPrefs)
#include "tst_KadPrefs.moc"
