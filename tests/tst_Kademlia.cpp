/// @file tst_Kademlia.cpp
/// @brief Tests for Kademlia.h — main DHT engine.

#include "TestFixtures.h"
#include "TestHelpers.h"

#include "app/AppContext.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadDefines.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadBuddyStore.h"
#include "kademlia/KadIndexed.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/KadUDPListener.h"
#include "utils/Opcodes.h"

#include <QFile>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;
using namespace eMule::kad;

class tst_Kademlia : public QObject {
    Q_OBJECT

private slots:
    void cleanup();
    void construct_notRunning();
    void instanceAvailableBeforeStart();
    void startStop_lifecycle();
    void isConnected_requiresContact();
    void appContextIsConnected_satisfiedByKadAlone();
    void publicIP_kadOutranksServer();
    void publicIP_usesServerWhenKadHasNone();
    void publicIP_kadValueIsConvertedToED2KOrder();
    void publicIP_ignoreKadIPReadsServerValue();
    void publicIP_kadIgnoredUntilConnected();
    void bootstrap_delegatesToListener();
    void processPacket_dispatches();
    void process_refreshesTheStoreCountersEveryTick();
    void process_reportsALostConnection();
    void recheckFirewalled_secondClickKeepsTcpCounts();
    void recheckFirewalled_sameNodesCountAgain();
    void firstCheck_keepsOpenVerdict();
    void lostOpenVerdict_isCheckedOnceMore();
    void isFirewalled_waitsForTrailingAcks();
    void buddySearchTarget_randomAfterTheFirstSearch();
    void buddyStore_roundTrip();
    void buddyStore_capEvictsOldestOffer();
    void buddyStore_dropsAfterOneMissOrExpiry();
    void buddyStore_takeDueNewestFirstAndSkipsRecent();
    void buddyStore_takeDueLeavesSkippedNodesUnasked();
    void buddyStore_damagedFileLoadsEmpty();
    void buddyStore_sessionVerdictRoundTrip();
    void isBuddyMissing_onlyWhenProvenFirewalled();
    void buddyStore_v1FileLoadsWithUnknownVerdict();
    void buddyStore_mostRecentBuddyFirstAndIgnoreReask();
};

void tst_Kademlia::cleanup()
{
    SearchManager::stopAllSearches();
}

void tst_Kademlia::construct_notRunning()
{
    Kademlia kad;
    QVERIFY(!kad.isRunning());
    QVERIFY(!kad.isConnected());
    QVERIFY(kad.isFirewalled()); // not running → considered firewalled
    QCOMPARE(kad.getKademliaUsers(), uint32{0});
    QCOMPARE(kad.getKademliaFiles(), uint32{0});
    QCOMPARE(kad.getTotalStoreKey(), uint32{0});
    QCOMPARE(kad.getTotalStoreSrc(), uint32{0});
    QCOMPARE(kad.getTotalStoreNotes(), uint32{0});
    QVERIFY(kad.getPrefs() == nullptr);
    QVERIFY(kad.getRoutingZone() == nullptr);
    QVERIFY(kad.getUDPListener() == nullptr);
    QVERIFY(kad.getIndexed() == nullptr);
}

// s_instance is set in the constructor (not in start()), so a manual connect
// from the GUI/IPC can reach Kademlia::instance() before Kad has been started —
// this is what stops the daemon returning 503 "Kademlia unavailable" when
// autoConnect is off. The constructed-but-not-running state must look exactly
// like the stopped state that every instance() caller already tolerates.
void tst_Kademlia::instanceAvailableBeforeStart()
{
    Kademlia kad;
    QCOMPARE(Kademlia::instance(), &kad);  // addressable without start()
    QVERIFY(!kad.isRunning());
    QVERIFY(!kad.isConnected());
    QVERIFY(kad.getPrefs() == nullptr);       // sub-objects still null, as when stopped
    QVERIFY(kad.getRoutingZone() == nullptr);
    QVERIFY(kad.getUDPListener() == nullptr);
}

void tst_Kademlia::startStop_lifecycle()
{
    Kademlia kad;
    QSignalSpy startedSpy(&kad, &Kademlia::started);
    QSignalSpy stoppedSpy(&kad, &Kademlia::stopped);

    kad.start();  // port 0 = OS-assigned random port
    QVERIFY(kad.isRunning());
    QVERIFY(kad.getPrefs() != nullptr);
    QVERIFY(kad.getRoutingZone() != nullptr);
    QVERIFY(kad.getUDPListener() != nullptr);
    QVERIFY(kad.getIndexed() != nullptr);
    QCOMPARE(startedSpy.count(), 1);

    kad.stop();
    QVERIFY(!kad.isRunning());
    QVERIFY(kad.getRoutingZone() == nullptr);
    QVERIFY(kad.getUDPListener() == nullptr);
    QVERIFY(kad.getIndexed() == nullptr);
    QCOMPARE(stoppedSpy.count(), 1);
}

void tst_Kademlia::isConnected_requiresContact()
{
    Kademlia kad;
    kad.start();
    QVERIFY(kad.isRunning());

    // Not connected until hasHadContact() is true
    QVERIFY(!kad.isConnected());

    kad.stop();
}

// theApp.isConnected() means "connected to *any* network", matching MFC
// CemuleApp::IsConnected() (Emule.cpp:1122). Kad alone must satisfy it — that is
// what keeps server UDP alive (stat pings, global search) in Kad-only mode via
// ServerConnect::sendUDPPacket(). Lives here rather than in a ServerList test
// because the Kad half is the arm that changed and this fixture already has it.
void tst_Kademlia::appContextIsConnected_satisfiedByKadAlone()
{
    QVERIFY2(theApp.serverConnect == nullptr,
             "fixture assumes no ED2K side, so Kad is the only arm under test");
    QVERIFY(!theApp.isConnected());  // neither network up

    Kademlia kad;
    kad.start();
    QVERIFY(kad.isRunning());
    QVERIFY(kad.getPrefs() != nullptr);

    // Running is not enough — Kad is only "connected" once it has had contact.
    QVERIFY(!kad.isConnected());
    QVERIFY(!theApp.isConnected());

    kad.getPrefs()->setLastContact();
    QVERIFY(kad.isConnected());
    QVERIFY(theApp.isConnected());  // Kad alone, no ED2K server

    kad.stop();
    QVERIFY(!theApp.isConnected());
}

// ---------------------------------------------------------------------------
// theApp.publicIP() priority: Kad -> ED2K server -> peer.
//
// Kad wins because KadPrefs::reportIPAddress() only commits an address two
// different nodes agreed on, while a server's claim is one unverified
// assertion. This deliberately inverts MFC (Emule.cpp:1542), where the stored
// ED2K value wins and Kad is only consulted when it is 0 — so these cases are
// what stops a future "restore MFC parity" pass from silently flipping it back.
//
// The value feeds Server::setServerKeyUDP()/serverKeyUDP(), so a wrong answer
// here means server UDP keys never match and stat pings never get obfuscated.
// ---------------------------------------------------------------------------

namespace {
/// theApp.publicIP() is process-global; restore it so case order stays free.
/// Reads publicIP(true) because setPublicIP() writes the ED2K-only slot —
/// restoring the Kad-inclusive value would store Kad's address as an ED2K one.
class ScopedPublicIP {
public:
    explicit ScopedPublicIP(uint32 ip) : m_saved(theApp.publicIP(true)) { theApp.setPublicIP(ip); }
    ~ScopedPublicIP() { theApp.setPublicIP(m_saved); }
    ScopedPublicIP(const ScopedPublicIP&) = delete;
    ScopedPublicIP& operator=(const ScopedPublicIP&) = delete;
private:
    uint32 m_saved;
};

// 10.20.30.40 in each convention. Kad puts the first octet in the MSB
// (see ipToString, KadMiscUtils.cpp:20); ED2K puts it in the LSB (ipstr,
// OtherFunctions.cpp:199). Deliberately asymmetric so a missing or doubled
// byte swap cannot pass by coincidence.
constexpr uint32 kKadOrderIP  = 0x0A141E28;
constexpr uint32 kED2KOrderIP = 0x281E140A;
} // namespace

void tst_Kademlia::publicIP_kadOutranksServer()
{
    ScopedPublicIP serverIP(0x0100007F);  // an ED2K-derived value is present...

    Kademlia kad;
    kad.start();
    kad.getPrefs()->setLastContact();
    QVERIFY(kad.isConnected());

    kad.getPrefs()->setIPAddress(kKadOrderIP);
    QCOMPARE(kad.getIPAddress(), kKadOrderIP);

    // ...and Kad still wins.
    QCOMPARE(theApp.publicIP(), kED2KOrderIP);

    kad.stop();
}

void tst_Kademlia::publicIP_usesServerWhenKadHasNone()
{
    ScopedPublicIP serverIP(kED2KOrderIP);

    Kademlia kad;
    kad.start();
    kad.getPrefs()->setLastContact();
    QVERIFY(kad.isConnected());

    // Explicit, not assumed: KadPrefs persists to preferencesKad.dat and reloads
    // it on start(), so an address committed by an earlier case survives into
    // this one.
    kad.getPrefs()->setIPAddress(0);
    QCOMPARE(kad.getIPAddress(), uint32{0});  // connected, but no external IP

    // Rank 2 applies: connected-but-IP-less Kad must not mask the ED2K value.
    QCOMPARE(theApp.publicIP(), kED2KOrderIP);

    kad.stop();
}

void tst_Kademlia::publicIP_kadValueIsConvertedToED2KOrder()
{
    ScopedPublicIP noServerIP(0);

    Kademlia kad;
    kad.start();
    kad.getPrefs()->setLastContact();
    kad.getPrefs()->setIPAddress(kKadOrderIP);

    // The whole point: assert the exact value, not merely non-zero. A missing
    // htonl yields a plausible-looking address that silently never matches a
    // server UDP key — indistinguishable from the bug this all exists to fix.
    QCOMPARE(theApp.publicIP(), kED2KOrderIP);
    QVERIFY2(theApp.publicIP() != kKadOrderIP, "Kad host order leaked into an ED2K value");

    kad.stop();
}

void tst_Kademlia::publicIP_ignoreKadIPReadsServerValue()
{
    ScopedPublicIP serverIP(0x0100007F);

    Kademlia kad;
    kad.start();
    kad.getPrefs()->setLastContact();
    kad.getPrefs()->setIPAddress(kKadOrderIP);

    // The escape hatch for callers that must agree with what a specific server
    // sees — notably server UDP key stamping, if Kad and the server ever differ.
    QCOMPARE(theApp.publicIP(true), uint32{0x0100007F});

    kad.stop();
}

void tst_Kademlia::publicIP_kadIgnoredUntilConnected()
{
    ScopedPublicIP serverIP(kED2KOrderIP);

    Kademlia kad;
    kad.start();
    kad.getPrefs()->setIPAddress(kKadOrderIP);
    QCOMPARE(kad.getIPAddress(), kKadOrderIP);  // Kad *has* an address...
    QVERIFY(!kad.isConnected());                // ...but no contact yet

    // A stale IP from a Kad session that never established contact must not
    // outrank a live server's view.
    QCOMPARE(theApp.publicIP(), kED2KOrderIP);

    kad.stop();
}

void tst_Kademlia::bootstrap_delegatesToListener()
{
    Kademlia kad;
    kad.start();

    QVERIFY(kad.getUDPListener() != nullptr);

    // Bootstrap sends a packet via the socket — verify it does not crash.
    kad.bootstrap(0x0A000001, 4672);

    kad.stop();
}

void tst_Kademlia::processPacket_dispatches()
{
    Kademlia kad;
    kad.start();

    // Send an unknown opcode — should not crash
    uint8 data[] = {0xFF};
    KadUDPKey senderKey(0);
    kad.processPacket(data, sizeof(data), 0x0A000001, 4672, false, senderKey);

    QVERIFY(true); // no crash

    kad.stop();
}

// SharedFileList::publish() caps concurrent stores on these counters; a 60 s refresh let
// one start per second through.
void tst_Kademlia::process_refreshesTheStoreCountersEveryTick()
{
    Kademlia kad;
    kad.start();
    QTest::qWait(1500);                  // first tick spends the 60 s status slot
    QCOMPARE(kad.getTotalStoreSrc(), uint32{0});

    const uint8 bytes[16] = {0x42};
    QVERIFY(SearchManager::prepareLookup(SearchType::StoreFile, true, UInt128(bytes)) != nullptr);
    QTRY_COMPARE_WITH_TIMEOUT(kad.getTotalStoreSrc(), uint32{1}, 3000);

    SearchManager::stopAllSearches();
    kad.stop();
}

// MFC stops Kad after 20 silent minutes; the port keeps it running and reports the loss.
void tst_Kademlia::process_reportsALostConnection()
{
    Kademlia kad;
    kad.start();
    QSignalSpy up(&kad, &Kademlia::connected);
    QSignalSpy down(&kad, &Kademlia::disconnected);

    kad.getPrefs()->setLastContact();
    QTRY_COMPARE_WITH_TIMEOUT(up.count(), 1, 3000);
    QCOMPARE(down.count(), 0);

    kad.getPrefs()->setLastContact(time(nullptr) - KADEMLIADISCONNECTDELAY - 1);
    QTRY_COMPARE_WITH_TIMEOUT(down.count(), 1, 3000);
    QVERIFY(kad.isRunning());
    QVERIFY(!kad.isConnected());

    kad.stop();
}

// Report 35: a second Recheck click within kFwRecheckHold reset the TCP counts, so
// the ACK already in was lost and Kad stayed firewalled.
void tst_Kademlia::recheckFirewalled_secondClickKeepsTcpCounts()
{
    Kademlia kad;
    kad.start();
    auto* prefs = kad.getPrefs();

    QVERIFY(kad.recheckFirewalled() != RecheckFirewallResult::NotRunning);
    QVERIFY(prefs->recheckIP());
    prefs->incFirewalled();   // first TCP ACK
    prefs->incRecheckIP();

    (void)kad.recheckFirewalled();
    QVERIFY(prefs->recheckIP());
    prefs->incFirewalled();   // second ACK: open only if the first was kept
    QVERIFY(!prefs->firewalled());

    kad.stop();
}

// Live run: the recheck right after connect asked the same nodes; their ACKs were
// refused as repeated and an open node showed firewalled for an hour.
void tst_Kademlia::recheckFirewalled_sameNodesCountAgain()
{
    ClientList clients;
    theApp.clientList = &clients;
    const auto guard = qScopeGuard([] { theApp.clientList = nullptr; });
    Kademlia kad;
    kad.start();
    auto* prefs = kad.getPrefs();

    const auto cycle = [&] {
        for (uint32 ip : {0x0100054Du, 0x0200064Du}) {
            clients.addKadFirewallRequest(ip);
            if (clients.takeKadFirewallAck(ip))
                prefs->incFirewalled();
        }
        for (uint32 i = 0; i < KADEMLIAFIREWALLCHECKS; ++i)
            prefs->incRecheckIP();
    };
    cycle();
    QVERIFY(!prefs->firewalled());
    QVERIFY(kad.recheckFirewalled() != RecheckFirewallResult::NotRunning);
    QVERIFY(prefs->recheckIP());
    cycle();
    QVERIFY(!prefs->firewalled());

    kad.stop();
}

// The HELLOs at start already check TCP; the check 10 s later must not drop the result.
void tst_Kademlia::firstCheck_keepsOpenVerdict()
{
    Kademlia kad;
    kad.start();
    if (Kademlia::shouldSkipFirewallChecks())
        QSKIP("firewall checks skipped in this environment");
    auto* prefs = kad.getPrefs();
    prefs->incFirewalled();
    prefs->incFirewalled();
    for (uint32 i = 0; i < KADEMLIAFIREWALLCHECKS; ++i)
        prefs->incRecheckIP();

    QVERIFY(kad.runFirewallCheck(true) == RecheckFirewallResult::Started);
    QVERIFY(!prefs->recheckIP());
    QVERIFY(!prefs->firewalled());

    // the user's recheck does start over
    (void)kad.recheckFirewalled();
    QVERIFY(prefs->recheckIP());

    kad.stop();
}

void tst_Kademlia::lostOpenVerdict_isCheckedOnceMore()
{
    Kademlia kad;
    kad.start();
    if (Kademlia::shouldSkipFirewallChecks())
        QSKIP("firewall checks skipped in this environment");
    auto* prefs = kad.getPrefs();
    prefs->incFirewalled();
    prefs->incFirewalled();
    prefs->setRecheckIP();          // last cycle open
    const auto noAcks = [&] {
        for (uint32 i = 0; i < KADEMLIAFIREWALLCHECKS; ++i)
            prefs->incRecheckIP(time(nullptr) - 100);
    };
    noAcks();
    QVERIFY(kad.isFirewalledVerified());
    kad.process();
    QVERIFY(prefs->recheckIP());    // asked again at once
    noAcks();
    QVERIFY(kad.isFirewalledVerified());
    kad.process();
    QVERIFY(!prefs->recheckIP());   // second time it stands

    kad.stop();
}

// Live run: the 4 FIREWALLED_RES came before the acks and Kad blinked firewalled.
void tst_Kademlia::isFirewalled_waitsForTrailingAcks()
{
    Kademlia kad;
    kad.start();
    auto* prefs = kad.getPrefs();
    if (Kademlia::shouldSkipFirewallChecks())
        QSKIP("firewall checks skipped in this environment");

    prefs->incFirewalled();   // cycle 1 open
    prefs->incFirewalled();
    prefs->setRecheckIP();
    const time_t now = time(nullptr);
    for (uint32 i = 0; i < KADEMLIAFIREWALLCHECKS; ++i)
        prefs->incRecheckIP(now);
    QVERIFY(prefs->firewalled());   // MFC rule unchanged
    QVERIFY(!kad.isFirewalled());   // acks still due

    prefs->setRecheckIP();          // cycle 2 ended firewalled
    for (uint32 i = 0; i < KADEMLIAFIREWALLCHECKS; ++i)
        prefs->incRecheckIP(now - kFwAckDisplayGrace);
    QVERIFY(kad.isFirewalled());

    kad.stop();
}

// The first buddy search asks the neighbours of ~kadID as MFC; later ones go elsewhere.
void tst_Kademlia::buddySearchTarget_randomAfterTheFirstSearch()
{
    const uint8 bytes[16] = {0x12, 0x34, 0x56, 0x78, 0x9A};
    const UInt128 kadId(bytes);
    UInt128 inverted(true);
    inverted.xorWith(kadId);

    QCOMPARE(Kademlia::buddySearchTarget(kadId, 0), inverted);
    const UInt128 second = Kademlia::buddySearchTarget(kadId, 1);
    const UInt128 third = Kademlia::buddySearchTarget(kadId, 2);
    QVERIFY(second != inverted);
    QVERIFY(third != inverted);
    QVERIFY(second != third);
}

namespace {

BuddyStore::Entry buddyEntry(uint32 ip, std::time_t offered = 0)
{
    BuddyStore::Entry e;
    e.ip = ip;
    e.udpPort = 4672;
    e.tcpPort = 4662;
    e.userHash.fill(static_cast<uint8>(ip));
    e.kadId = UInt128(ip);
    e.connectOptions = 0x0B;
    e.lastOffered = offered;
    return e;
}

} // namespace

void tst_Kademlia::buddyStore_roundTrip()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QLatin1StringView(kBuddyStoreFileName));
    const std::time_t now = 1'800'000'000;

    BuddyStore store;
    store.noteOffer(buddyEntry(0x4D010203), now);
    store.noteConnected(0x4D010203, 4662, now + 5);
    QVERIFY(store.save(path, now + 10));

    BuddyStore loaded;
    loaded.load(path, now + 20);
    QCOMPARE(loaded.entries().size(), size_t{1});
    const auto& e = loaded.entries().front();
    QCOMPARE(e.ip, uint32{0x4D010203});
    QCOMPARE(e.udpPort, uint16{4672});
    QCOMPARE(e.tcpPort, uint16{4662});
    QCOMPARE(e.userHash[0], uint8{0x03});
    QVERIFY(e.kadId == UInt128(uint32{0x4D010203}));
    QCOMPARE(e.connectOptions, uint8{0x0B});
    QCOMPARE(e.lastOffered, now);
    QCOMPARE(e.lastConnected, now + 5);
}

void tst_Kademlia::buddyStore_capEvictsOldestOffer()
{
    BuddyStore store;
    const std::time_t now = 1'800'000'000;
    for (uint32 i = 0; i < BuddyStore::kMaxEntries + 1; ++i)
        store.noteOffer(buddyEntry(0x0A000001 + i), now + i);
    QCOMPARE(store.entries().size(), BuddyStore::kMaxEntries);
    QVERIFY(std::ranges::none_of(store.entries(), [](const auto& e) { return e.ip == 0x0A000001; }));

    // A repeated offer refreshes, it takes no second slot.
    store.noteOffer(buddyEntry(0x0A000002), now + 100);
    QCOMPARE(store.entries().size(), BuddyStore::kMaxEntries);
}

// A node the caller skips (failed buddy link) is neither asked nor stamped, so no miss drops it.
void tst_Kademlia::buddyStore_takeDueLeavesSkippedNodesUnasked()
{
    BuddyStore store;
    const std::time_t now = 1'800'000'000;
    store.noteOffer(buddyEntry(0x0A000001), now);
    store.noteOffer(buddyEntry(0x0A000002), now);

    const std::time_t ask = now + BuddyStore::kReaskSecs;
    const auto due = store.takeDue(ask, false, [](uint32 ip) { return ip == 0x0A000002; });
    QCOMPARE(due.size(), size_t{1});
    QCOMPARE(due.front().ip, uint32{0x0A000001});

    // Not skipped any more: .2 is due at once and still known.
    const auto later = store.takeDue(ask + 10);
    QCOMPARE(later.size(), size_t{1});
    QCOMPARE(later.front().ip, uint32{0x0A000002});
}

void tst_Kademlia::buddyStore_dropsAfterOneMissOrExpiry()
{
    BuddyStore store;
    const std::time_t now = 1'800'000'000;
    store.noteOffer(buddyEntry(0x0A000001), now);
    store.noteOffer(buddyEntry(0x0A000002), now);

    const std::time_t ask = now + BuddyStore::kReaskSecs;
    QCOMPARE(store.takeDue(ask).size(), size_t{2});
    // .1 answers, .2 stays silent.
    store.noteOffer(buddyEntry(0x0A000001), ask + 1);

    // Still inside the answer window: nobody is a miss yet.
    QCOMPARE(store.takeDue(ask + 10).size(), size_t{0});
    QCOMPARE(store.entries().size(), size_t{2});

    // One miss drops .2.
    const auto due = store.takeDue(ask + BuddyStore::kReaskSecs);
    QCOMPARE(due.size(), size_t{1});
    QCOMPARE(due.front().ip, uint32{0x0A000001});
    QCOMPARE(store.entries().size(), size_t{1});

    // Never asked, but no offer for 14 days.
    BuddyStore stale;
    stale.noteOffer(buddyEntry(0x0A000003), now);
    QCOMPARE(stale.takeDue(now + BuddyStore::kExpireSecs - 1).size(), size_t{1});
    BuddyStore expired;
    expired.noteOffer(buddyEntry(0x0A000003), now);
    QVERIFY(expired.takeDue(now + BuddyStore::kExpireSecs).empty());
    QVERIFY(expired.entries().empty());
}

void tst_Kademlia::buddyStore_takeDueNewestFirstAndSkipsRecent()
{
    BuddyStore store;
    const std::time_t now = 1'800'000'000;
    for (uint32 i = 0; i < BuddyStore::kAskPerSearch + 2; ++i)
        store.noteOffer(buddyEntry(0x0A000001 + i), now + i);

    const auto first = store.takeDue(now + 100);
    QCOMPARE(first.size(), BuddyStore::kAskPerSearch);
    QCOMPARE(first.front().ip, uint32{0x0A000001 + BuddyStore::kAskPerSearch + 1});

    // The rest next; the ones just asked wait kReaskSecs.
    const auto second = store.takeDue(now + 101);
    QCOMPARE(second.size(), size_t{2});
    QCOMPARE(second.back().ip, uint32{0x0A000001});
}

void tst_Kademlia::buddyStore_damagedFileLoadsEmpty()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QLatin1StringView(kBuddyStoreFileName));
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray("\x01\x05\x00\x00\x00\x01\x02", 7));   // count 5, then cut short
    f.close();

    BuddyStore store;
    store.load(path, 1'800'000'000);
    QVERIFY(store.entries().empty());
}

// Blue Kad arrow: not before the firewall check ended, gone with a buddy; each change is signalled
void tst_Kademlia::isBuddyMissing_onlyWhenProvenFirewalled()
{
    eMule::testing::KadFixture fixture;   // firewalled
    Kademlia& kad = fixture.kad();
    fixture.kadPrefs().setLastContact();
    UDPFirewallTester::reset();
    eMule::ClientList list;
    eMule::theApp.clientList = &list;
    auto guard = qScopeGuard([] { eMule::theApp.clientList = nullptr; });
    QVERIFY(kad.isConnected());

    QVERIFY(!kad.isBuddyMissing());   // still checking
    kad.notifyFirewallStateChange();
    QSignalSpy spy(&kad, &Kademlia::firewallStatusChanged);
    kad.m_sessionVerdict = BuddyStore::SessionVerdict::Firewalled;
    QVERIFY(kad.isBuddyMissing());
    kad.notifyFirewallStateChange();
    QCOMPARE(spy.count(), 1);

    eMule::UpDownClient buddy;
    list.setBuddy(&buddy, eMule::BuddyStatus::Connecting);
    QVERIFY(kad.isBuddyMissing());
    list.setBuddy(&buddy, eMule::BuddyStatus::Connected);
    QVERIFY(!kad.isBuddyMissing());
    kad.notifyFirewallStateChange();
    QCOMPARE(spy.count(), 2);

    list.setBuddy(nullptr, eMule::BuddyStatus::None);
    QVERIFY(kad.isBuddyMissing());
    fixture.kadPrefs().incFirewalled();   // two acks: open
    fixture.kadPrefs().incFirewalled();
    QVERIFY(!kad.isBuddyMissing());
}

void tst_Kademlia::buddyStore_sessionVerdictRoundTrip()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QLatin1StringView(kBuddyStoreFileName));
    const std::time_t now = 1'800'000'000;

    BuddyStore store;
    QCOMPARE(store.lastSessionVerdict(), BuddyStore::SessionVerdict::Unknown);
    store.noteOffer(buddyEntry(0x4D010203), now);
    store.setLastSessionVerdict(BuddyStore::SessionVerdict::Firewalled);
    QVERIFY(store.save(path, now));

    BuddyStore loaded;
    loaded.load(path, now + 1);
    QCOMPARE(loaded.lastSessionVerdict(), BuddyStore::SessionVerdict::Firewalled);
    QCOMPARE(loaded.entries().size(), size_t{1});

    // Empty store still keeps the verdict
    BuddyStore open;
    open.setLastSessionVerdict(BuddyStore::SessionVerdict::Open);
    QVERIFY(open.save(path, now));
    loaded.load(path, now + 1);
    QCOMPARE(loaded.lastSessionVerdict(), BuddyStore::SessionVerdict::Open);
    QVERIFY(loaded.entries().empty());
}

void tst_Kademlia::buddyStore_v1FileLoadsWithUnknownVerdict()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QLatin1StringView(kBuddyStoreFileName));
    // v1: version, count, ip, udp, tcp, hash, kadId, options, offered, asked, connected
    QByteArray v1;
    v1.append('\x01');
    v1.append(QByteArray::fromHex("01000000"));
    v1.append(QByteArray::fromHex("6d5c2c02" "4012" "3612"));
    v1.append(QByteArray(16, '\x11'));
    v1.append(QByteArray(16, '\0'));
    v1.append('\x03');
    v1.append(QByteArray::fromHex("89b1d46a00000000"));
    v1.append(QByteArray(8, '\0'));
    v1.append(QByteArray::fromHex("8ab1d46a00000000"));
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(v1);
    f.close();

    BuddyStore store;
    store.load(path, 0x6ad4b189 + 60);
    QCOMPARE(store.lastSessionVerdict(), BuddyStore::SessionVerdict::Unknown);
    QCOMPARE(store.entries().size(), size_t{1});
    QCOMPARE(store.entries().front().ip, uint32{0x022c5c6d});
    QCOMPARE(store.entries().front().tcpPort, uint16{4662});
}

void tst_Kademlia::buddyStore_mostRecentBuddyFirstAndIgnoreReask()
{
    BuddyStore store;
    const std::time_t now = 1'800'000'000;
    // .1 offered last, but .2 was the most recent buddy link
    store.noteOffer(buddyEntry(0x0A000002), now);
    store.noteOffer(buddyEntry(0x0A000001), now + 50);
    store.noteConnected(0x0A000002, 4662, now + 10);

    const auto first = store.takeDue(now + 100);
    QCOMPARE(first.size(), size_t{2});
    QCOMPARE(first.front().ip, uint32{0x0A000002});
    QCOMPARE(first.back().ip, uint32{0x0A000001});

    // Both answer; inside the reask window only the on-connect ask gets them
    store.noteOffer(buddyEntry(0x0A000001), now + 101);
    store.noteOffer(buddyEntry(0x0A000002), now + 101);
    QVERIFY(store.takeDue(now + 200).empty());
    const auto again = store.takeDue(now + 200, /*ignoreReask*/ true);
    QCOMPARE(again.size(), size_t{2});
    QCOMPARE(again.front().ip, uint32{0x0A000002});
}

QTEST_GUILESS_MAIN(tst_Kademlia)
#include "tst_Kademlia.moc"
