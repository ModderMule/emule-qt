/// @file tst_PortMapper.cpp
/// @brief Tests for the port-mapping facade: backend race, tie-breaking,
///        desired-state diffing, renewal and release.
///
/// Runs entirely against a fake backend — no sockets, no router. That is the
/// point of PortMapper never touching ListenSocket/ClientUDPSocket directly:
/// the whole state machine is reachable from a unit test.

#include <QScopeGuard>
#include "prefs/Preferences.h"
#include "app/AppContext.h"
#include "TestHelpers.h"
#include "TestFixtures.h"
#include "client/UpDownClient.h"
#include "files/PartFile.h"
#include "transfer/DownloadQueue.h"
#include "portmap/PortMapBackend.h"
#include "portmap/PortMapper.h"
#include "kademlia/KadPrefs.h"

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

using namespace eMule;

namespace {

/// A scriptable PortMapBackend. Replies asynchronously (via a zero-timer) by default, so
/// the real queued-signal ordering is exercised rather than a synchronous shortcut.
/// setRepliesSynchronously() switches to answering inline — not a shortcut either, but the
/// other thing real backends do; see the note on
/// race_synchronousFailureDoesNotCorruptTheRace().
class FakeBackend : public PortMapBackend {
    Q_OBJECT

public:
    explicit FakeBackend(PortMapMethod method, bool available = true,
                         QObject* parent = nullptr)
        : PortMapBackend(parent), m_method(method), m_available(available)
    {
    }

    [[nodiscard]] PortMapMethod method() const override { return m_method; }
    [[nodiscard]] bool supports(PortMapFamily family) const override
    {
        return family == PortMapFamily::IPv4 || m_supportsIPv6;
    }

    void probe(int budgetMs) override
    {
        probeBudgetMs = budgetMs;
        ++probeCalls;
        if (m_probeDeferred)
            return;   // the test answers by hand via answerProbe()
        QTimer::singleShot(0, this, [this] { emit probeFinished(m_available, QString()); });
    }

    /// Answer a deferred probe. Models UPnP, whose discovery can outlast the round.
    void answerProbe(bool available)
    {
        emit probeFinished(available, QStringLiteral("scripted"));
    }

    void requestMapping(const PortMapRequest& request, uint32 lifetimeSecs) override
    {
        ++mapCalls;
        auto reply = [this, request, lifetimeSecs] {
            PortMapping mapping;
            mapping.request = request;
            mapping.method = m_method;
            mapping.lifetimeSecs = m_grantedLifetime > 0 ? m_grantedLifetime : lifetimeSecs;
            mapping.externalAddress = m_externalAddress;
            mapping.externalPort = m_portOffset == 0
                                       ? request.internalPort
                                       : uint16(request.internalPort + m_portOffset);
            if (m_failMappings) {
                emit mappingResult(mapping, false, QStringLiteral("scripted failure"));
                return;
            }
            if (!m_externalAddress.isNull())
                emit externalAddressLearned(m_externalAddress);
            emit mappingResult(mapping, true, QString());
        };
        // Synchronous is not a shortcut, it is the other real case: UdpMappingBackend
        // answers inline for "no gateway for this family", "could not encode request" and
        // "could not open a socket", which lands mappingResult back in PortMapper while
        // tryNextCandidate() is still issuing this candidate's requests.
        if (m_repliesSynchronously)
            reply();
        else
            QTimer::singleShot(0, this, reply);
    }

    void releaseMapping(const PortMapping& mapping) override
    {
        released.push_back(mapping.request.purpose);
    }

    void shutdown() override { ++shutdownCalls; }

    // Scripting knobs
    void setAvailable(bool value) { m_available = value; }
    void setPortOffset(int offset) { m_portOffset = offset; }
    void setFailMappings(bool value) { m_failMappings = value; }
    void setExternalAddress(const Address& address) { m_externalAddress = address; }
    void setGrantedLifetime(uint32 secs) { m_grantedLifetime = secs; }
    void setSupportsIPv6(bool value) { m_supportsIPv6 = value; }
    void setRepliesSynchronously(bool value) { m_repliesSynchronously = value; }
    void setProbeDeferred(bool value) { m_probeDeferred = value; }

    int mapCalls = 0;
    int probeCalls = 0;
    int probeBudgetMs = 0;
    int shutdownCalls = 0;
    std::vector<PortMapPurpose> released;

private:
    PortMapMethod m_method;
    bool    m_available = true;
    bool    m_failMappings = false;
    bool    m_supportsIPv6 = false;
    bool    m_repliesSynchronously = false;
    bool    m_probeDeferred = false;
    int     m_portOffset = 0;
    uint32  m_grantedLifetime = 0;
    Address m_externalAddress;
};

PortMapRequest makeRequest(PortMapPurpose purpose, uint16 port,
                           PortMapProtocol protocol = PortMapProtocol::Tcp,
                           PortMapFamily family = PortMapFamily::IPv4)
{
    PortMapRequest r;
    r.purpose = purpose;
    r.protocol = protocol;
    r.family = family;
    r.internalPort = port;
    return r;
}

std::vector<PortMapRequest> defaultDesired()
{
    return {makeRequest(PortMapPurpose::Ed2kTcp, 4662, PortMapProtocol::Tcp),
            makeRequest(PortMapPurpose::Ed2kClientUdp, 4672, PortMapProtocol::Udp)};
}

constexpr const char* kPublicIp = "93.184.216.34";
constexpr const char* kCgnatIp = "100.83.250.167";

} // namespace

class tst_PortMapper : public QObject {
    Q_OBJECT

private slots:
    void singleBackend_mapsAndReportsMapped();
    void race_prefersPcpWhenBothSucceed();
    void race_exactPortMatchBeatsProtocolPreference();
    void race_fallsBackWhenPreferredIsUnavailable();
    void race_preferredMethodIsTriedFirst();
    void race_learnedMethodIsEmittedForPersistence();
    void race_noBackendAvailableReportsNotMapped();
    void race_allMappingsFailReportsFailed();
    void race_losingBackendMappingsAreReleased();
    void race_synchronousGrantWinsCleanly();
    void race_synchronousFailureDoesNotCorruptTheRace();
    void race_slowBackendKeepsTheRoundOpen();
    void race_probeAnswerAfterTheRoundClosesIsStillUsed();
    void race_lateProbeIsIgnoredOnceSomethingIsMapped();

    void status_portMismatchIsMappedAndAdvertised();
    void mappedPort_peerOnOurLocalPortIsASource();
    void advertisedPort_ignoresAnUnreachableMapping();
    void advertisedPort_followsTheBoundPortNotThePreference();
    void status_cgnatExternalAddressIsDegraded();

    void desired_diffReleasesRemovedAndAddsNew();
    void desired_unchangedEntriesAreNotRemapped();
    void desired_ipv6RequestSkippedByIPv4OnlyBackend();

    void renewal_firesAndRefreshesTheMapping();
    void stop_releasesEachMappingExactlyOnce();
    void stop_withoutReleaseLeavesMappingsAlone();
    void disabled_maskReportsDisabled();

private:
    /// Drive the event loop until the mapper leaves Probing/Trialling.
    static void settle(PortMapper& mapper)
    {
        QTRY_VERIFY_WITH_TIMEOUT(mapper.status() != PortMapStatus::Probing
                                     && mapper.status() != PortMapStatus::Unknown,
                                 2000);
    }
};

// ---------------------------------------------------------------------------

void tst_PortMapper::singleBackend_mapsAndReportsMapped()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
    QCOMPARE(mapper.activeMethod(), PortMapMethod::UPnP);
    QCOMPARE(mapper.mappings().size(), std::size_t(2));
    QCOMPARE(mapper.externalPort(PortMapPurpose::Ed2kTcp, PortMapProtocol::Tcp), uint16(4662));
    QCOMPARE(mapper.externalPort(PortMapPurpose::Ed2kClientUdp, PortMapProtocol::Udp),
             uint16(4672));
    QCOMPARE(mapper.externalAddress().toString(), QString::fromLatin1(kPublicIp));
}

void tst_PortMapper::race_prefersPcpWhenBothSucceed()
{
    PortMapper mapper;
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    upnp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    pcp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    // Deliberately add UPnP first: preference must come from the ordinal, not
    // from registration order.
    mapper.addBackendForTest(std::move(upnp));
    mapper.addBackendForTest(std::move(pcp));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.activeMethod(), PortMapMethod::Pcp);
    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
}

void tst_PortMapper::race_exactPortMatchBeatsProtocolPreference()
{
    PortMapper mapper;
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    // PCP is preferred by ordinal, but grants a different external port — which
    // eD2K cannot advertise, so it would be a silent LowID. UPnP must win.
    pcp->setPortOffset(1000);
    pcp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    upnp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(pcp));
    mapper.addBackendForTest(std::move(upnp));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.activeMethod(), PortMapMethod::UPnP);
    QCOMPARE(mapper.externalPort(PortMapPurpose::Ed2kTcp, PortMapProtocol::Tcp), uint16(4662));
    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
}

void tst_PortMapper::race_fallsBackWhenPreferredIsUnavailable()
{
    PortMapper mapper;
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp, /*available=*/false);
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    upnp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(pcp));
    mapper.addBackendForTest(std::move(upnp));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.activeMethod(), PortMapMethod::UPnP);
}

void tst_PortMapper::race_preferredMethodIsTriedFirst()
{
    PortMapper mapper;
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* pcpRaw = pcp.get();
    auto* upnpRaw = upnp.get();
    pcp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    upnp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(pcp));
    mapper.addBackendForTest(std::move(upnp));
    // Last run learned UPnP, so it is tried before PCP and — being exact — wins
    // without PCP ever being asked to map.
    mapper.setPreferredMethod(PortMapMethod::UPnP);
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.activeMethod(), PortMapMethod::UPnP);
    QCOMPARE(upnpRaw->mapCalls, 2);
    QCOMPARE(pcpRaw->mapCalls, 0);
}

void tst_PortMapper::race_learnedMethodIsEmittedForPersistence()
{
    PortMapper mapper;
    QSignalSpy spy(&mapper, &PortMapper::preferredMethodLearned);
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    pcp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(pcp));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<PortMapMethod>(), PortMapMethod::Pcp);
}

void tst_PortMapper::race_noBackendAvailableReportsNotMapped()
{
    PortMapper mapper;
    mapper.addBackendForTest(
        std::make_unique<FakeBackend>(PortMapMethod::Pcp, /*available=*/false));
    mapper.addBackendForTest(
        std::make_unique<FakeBackend>(PortMapMethod::UPnP, /*available=*/false));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.status(), PortMapStatus::NotMapped);
    QCOMPARE(mapper.activeMethod(), PortMapMethod::None);
    QVERIFY(mapper.mappings().empty());
}

void tst_PortMapper::race_allMappingsFailReportsFailed()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    backend->setFailMappings(true);
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.status(), PortMapStatus::Failed);
    QVERIFY(mapper.mappings().empty());
}

void tst_PortMapper::race_losingBackendMappingsAreReleased()
{
    PortMapper mapper;
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* pcpRaw = pcp.get();
    pcp->setPortOffset(1000);   // will lose to UPnP's exact match
    pcp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    upnp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(pcp));
    mapper.addBackendForTest(std::move(upnp));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.activeMethod(), PortMapMethod::UPnP);
    // The loser's mappings must not be left behind on the router.
    QCOMPARE(pcpRaw->released.size(), std::size_t(2));
}

// ---------------------------------------------------------------------------
// A backend that answers inline, from within tryNextCandidate()'s request loop
//
// UdpMappingBackend does exactly this for "no gateway for this family", "could not encode
// request" and "could not open a socket", so mappingResult can arrive while the loop is
// still issuing requests for the same candidate. Advancing the race from in there resets
// m_trial* underneath that loop; both cases below drive it and assert the bookkeeping
// survives. No settle() before the assertions in the all-synchronous case on purpose —
// the race must already be over by the time start() returns.
// ---------------------------------------------------------------------------

void tst_PortMapper::race_synchronousGrantWinsCleanly()
{
    PortMapper mapper;
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    auto* pcpRaw = pcp.get();
    pcp->setRepliesSynchronously(true);
    pcp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(pcp));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);   // probe() is still asynchronous, so the race needs one turn

    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
    QCOMPARE(mapper.activeMethod(), PortMapMethod::Pcp);
    QCOMPARE(mapper.mappings().size(), std::size_t(2));
    // One request per desired mapping, not a second round from a reset mid-loop.
    QCOMPARE(pcpRaw->mapCalls, 2);
    QCOMPARE(mapper.externalPort(PortMapPurpose::Ed2kTcp, PortMapProtocol::Tcp), uint16(4662));
}

void tst_PortMapper::race_synchronousFailureDoesNotCorruptTheRace()
{
    PortMapper mapper;
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* pcpRaw = pcp.get();
    auto* upnpRaw = upnp.get();
    // PCP is tried first (lower ordinal) and refuses every request inline; UPnP then has
    // to win from a trial state that the nested evaluateTrial() must not have mangled.
    pcp->setRepliesSynchronously(true);
    pcp->setFailMappings(true);
    upnp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(pcp));
    mapper.addBackendForTest(std::move(upnp));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
    QCOMPARE(mapper.activeMethod(), PortMapMethod::UPnP);
    QCOMPARE(mapper.mappings().size(), std::size_t(2));
    QCOMPARE(pcpRaw->mapCalls, 2);
    QCOMPARE(upnpRaw->mapCalls, 2);
    // Nothing was granted by PCP, so there is nothing of its to release.
    QCOMPARE(pcpRaw->released.size(), std::size_t(0));
}

// ---------------------------------------------------------------------------
// Slow probes (issue #5)
// ---------------------------------------------------------------------------

void tst_PortMapper::race_slowBackendKeepsTheRoundOpen()
{
    // UPnP discovery is SSDP's fixed collection window plus one HTTP description
    // fetch per SSDP responder plus the SOAP calls — 7.2 s measured on an ordinary
    // consumer LAN. Closing the round on the fast backends' schedule declared such a
    // router unmappable, and every re-probe repeated the verdict.
    PortMapper mapper;
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp, /*available=*/false);
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* upnpRaw = upnp.get();
    upnp->setProbeDeferred(true);
    upnp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(pcp));
    mapper.addBackendForTest(std::move(upnp));
    mapper.setProbeTimeoutsForTest(/*graceMs=*/40, /*totalMs=*/4000);
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();

    // The whole budget is what a slow backend gets to work with, not the grace.
    QCOMPARE(upnpRaw->probeBudgetMs, 4000);

    // Past the grace with nothing available and UPnP still working: the round waits.
    QTest::qWait(200);
    QCOMPARE(mapper.status(), PortMapStatus::Probing);

    upnpRaw->answerProbe(true);
    settle(mapper);

    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
    QCOMPARE(mapper.activeMethod(), PortMapMethod::UPnP);
    QCOMPARE(mapper.mappings().size(), std::size_t(2));
}

void tst_PortMapper::race_probeAnswerAfterTheRoundClosesIsStillUsed()
{
    // Even the extended budget can be overrun. The answer is the same every round,
    // so dropping it does not cost one mapping — it costs all of them.
    PortMapper mapper;
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* upnpRaw = upnp.get();
    upnp->setProbeDeferred(true);
    upnp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(upnp));
    mapper.setProbeTimeoutsForTest(/*graceMs=*/20, /*totalMs=*/40);
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();

    QTRY_COMPARE(mapper.status(), PortMapStatus::NotMapped);

    upnpRaw->answerProbe(true);
    settle(mapper);

    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
    QCOMPARE(mapper.activeMethod(), PortMapMethod::UPnP);
    QCOMPARE(mapper.mappings().size(), std::size_t(2));

    // The failed round armed the re-probe backoff; adopting the late answer has to
    // disarm it, or it would re-race and tear the fresh mapping down.
    const int probesAfterAdoption = upnpRaw->probeCalls;
    QTest::qWait(150);
    QCOMPARE(upnpRaw->probeCalls, probesAfterAdoption);
    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
}

void tst_PortMapper::race_lateProbeIsIgnoredOnceSomethingIsMapped()
{
    PortMapper mapper;
    auto pcp = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    auto upnp = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* upnpRaw = upnp.get();
    pcp->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    upnp->setProbeDeferred(true);
    mapper.addBackendForTest(std::move(pcp));
    mapper.addBackendForTest(std::move(upnp));
    mapper.setProbeTimeoutsForTest(/*graceMs=*/40, /*totalMs=*/4000);
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();

    // PCP answered available, so the round is not held open for UPnP.
    settle(mapper);
    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
    QCOMPARE(mapper.activeMethod(), PortMapMethod::Pcp);

    upnpRaw->answerProbe(true);
    QTest::qWait(50);

    QCOMPARE(mapper.activeMethod(), PortMapMethod::Pcp);
    QCOMPARE(upnpRaw->mapCalls, 0);
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

void tst_PortMapper::status_portMismatchIsMappedAndAdvertised()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    backend->setPortOffset(1000);
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    // N4: a grant on another port works, as long as that is the port we advertise.
    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
    QCOMPARE(mapper.externalPort(PortMapPurpose::Ed2kTcp, PortMapProtocol::Tcp), uint16(5662));

    const uint16 oldTcp = thePrefs.port();
    const uint16 oldUdp = thePrefs.udpPort();
    thePrefs.setPort(4662);
    thePrefs.setUdpPort(4672);
    theApp.portMapper = &mapper;
    const auto restore = qScopeGuard([oldTcp, oldUdp] {
        theApp.portMapper = nullptr;
        thePrefs.setPort(oldTcp);
        thePrefs.setUdpPort(oldUdp);
    });
    QCOMPARE(theApp.advertisedTcpPort(), uint16(5662));
    QCOMPARE(theApp.advertisedUdpPort(), uint16(5672));
    QVERIFY(theApp.isOwnTcpPort(4662));   // a peer may still know the old one
    QVERIFY(theApp.isOwnTcpPort(5662));
    QVERIFY(!theApp.isOwnTcpPort(6662));

    // Without a mapper it is simply the port we listen on
    theApp.portMapper = nullptr;
    QCOMPARE(theApp.advertisedTcpPort(), uint16(4662));
    QCOMPARE(theApp.advertisedUdpPort(), uint16(4672));
}

// #383: mapped to 5662, another client behind our public IP may have 4662 there.
void tst_PortMapper::mappedPort_peerOnOurLocalPortIsASource()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    backend->setPortOffset(1000);
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    eMule::testing::KadFixture kad{eMule::testing::KadMode::Connected};
    const Address ourIP = Address::fromString(QStringLiteral("77.66.55.40"));
    kad.kadPrefs().setIPAddress(ourIP.toUint32());
    const uint16 oldTcp = thePrefs.port();
    thePrefs.setPort(4662);
    theApp.portMapper = &mapper;
    const auto restore = qScopeGuard([oldTcp] {
        theApp.portMapper = nullptr;
        thePrefs.setPort(oldTcp);
    });
    QCOMPARE(theApp.advertisedTcpPort(), uint16(5662));

    DownloadQueue queue;
    auto* file = new PartFile;
    uint8 fileHash[16];
    std::memset(fileHash, 0x33, sizeof(fileHash));
    file->setFileHash(fileHash);
    queue.addDownload(file);

    uint8 otherHash[16];
    std::memset(otherHash, 0x5F, sizeof(otherHash));
    const auto accepted = [&](uint16 port, bool withHash) {
        auto source = std::make_unique<UpDownClient>(port, ourIP.toUint32(), 0, 0, file, false);
        if (withHash)
            source->setUserHash(otherHash);
        if (queue.checkAndAddSource(file, source.get()) != source.get())
            return false;
        source.release();   // the file has it now
        return true;
    };
    QVERIFY(!accepted(5662, true));    // our public endpoint
    QVERIFY(!accepted(4662, false));   // could be an old record of us
    QVERIFY(accepted(4662, true));     // someone else's hash

    queue.deleteAll();
}

// A mapping on an address nobody can reach must not change what we advertise.
void tst_PortMapper::advertisedPort_ignoresAnUnreachableMapping()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    backend->setPortOffset(1000);
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kCgnatIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);
    QCOMPARE(mapper.status(), PortMapStatus::Degraded);

    const uint16 oldTcp = thePrefs.port();
    thePrefs.setPort(4662);
    theApp.portMapper = &mapper;
    const auto restore = qScopeGuard([oldTcp] {
        theApp.portMapper = nullptr;
        thePrefs.setPort(oldTcp);
    });
    QCOMPARE(theApp.mappedTcpPort(), uint16(0));
    QCOMPARE(theApp.advertisedTcpPort(), uint16(4662));
}

void tst_PortMapper::status_cgnatExternalAddressIsDegraded()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    // Exactly what the dev FRITZ!Box reports: the mapping succeeds while the
    // port stays unreachable from the Internet.
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kCgnatIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.status(), PortMapStatus::Degraded);
}

// ---------------------------------------------------------------------------
// Desired-state diffing
// ---------------------------------------------------------------------------

void tst_PortMapper::desired_diffReleasesRemovedAndAddsNew()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* raw = backend.get();
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);
    QCOMPARE(mapper.mappings().size(), std::size_t(2));

    // Drop the UDP mapping, add the web-server one.
    mapper.setDesiredMappings({makeRequest(PortMapPurpose::Ed2kTcp, 4662),
                               makeRequest(PortMapPurpose::WebServer, 4711)});
    QTRY_COMPARE(mapper.mappings().size(), std::size_t(2));

    QCOMPARE(raw->released.size(), std::size_t(1));
    QCOMPARE(raw->released.front(), PortMapPurpose::Ed2kClientUdp);
    QCOMPARE(mapper.externalPort(PortMapPurpose::WebServer, PortMapProtocol::Tcp), uint16(4711));
    QCOMPARE(mapper.externalPort(PortMapPurpose::Ed2kClientUdp, PortMapProtocol::Udp), uint16(0));
}

void tst_PortMapper::desired_unchangedEntriesAreNotRemapped()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* raw = backend.get();
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);
    const int callsAfterStart = raw->mapCalls;

    // Re-declaring the same desired state must be a no-op on the wire.
    mapper.setDesiredMappings(defaultDesired());
    QTest::qWait(30);
    QCOMPARE(raw->mapCalls, callsAfterStart);
    QVERIFY(raw->released.empty());
}

void tst_PortMapper::desired_ipv6RequestSkippedByIPv4OnlyBackend()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::NatPmp);
    backend->setSupportsIPv6(false);   // NAT-PMP is IPv4-only by specification
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(
        {makeRequest(PortMapPurpose::Ed2kTcp, 4662, PortMapProtocol::Tcp),
         makeRequest(PortMapPurpose::Ed2kTcp, 4662, PortMapProtocol::Tcp,
                     PortMapFamily::IPv6)});
    mapper.start();
    settle(mapper);

    QCOMPARE(mapper.mappings().size(), std::size_t(1));
    QCOMPARE(mapper.externalPort(PortMapPurpose::Ed2kTcp, PortMapProtocol::Tcp,
                                 PortMapFamily::IPv6),
             uint16(0));
}

// ---------------------------------------------------------------------------
// Renewal and teardown
// ---------------------------------------------------------------------------

void tst_PortMapper::renewal_firesAndRefreshesTheMapping()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    auto* raw = backend.get();
    backend->setGrantedLifetime(7200);
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setRenewalRandomForTest(0.0);
    mapper.setRenewalOverrideMsForTest(20);
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    const int callsAfterStart = raw->mapCalls;
    QTRY_VERIFY_WITH_TIMEOUT(raw->mapCalls > callsAfterStart, 2000);
    // Still healthy after renewing — the mapping is refreshed, not duplicated.
    QCOMPARE(mapper.mappings().size(), std::size_t(2));
    QCOMPARE(mapper.status(), PortMapStatus::Mapped);
}

void tst_PortMapper::stop_releasesEachMappingExactlyOnce()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* raw = backend.get();
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    mapper.stop(/*releaseMappings=*/true);
    QCOMPARE(raw->released.size(), std::size_t(2));
    QCOMPARE(raw->shutdownCalls, 1);
    QVERIFY(mapper.mappings().empty());
}

void tst_PortMapper::stop_withoutReleaseLeavesMappingsAlone()
{
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::UPnP);
    auto* raw = backend.get();
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);

    // closeUPnPOnExit=false: leave the mappings in place so a restart reclaims
    // the same ports instead of racing another host for them.
    mapper.stop(/*releaseMappings=*/false);
    QVERIFY(raw->released.empty());
    QVERIFY(mapper.mappings().empty());
}

void tst_PortMapper::disabled_maskReportsDisabled()
{
    PortMapper mapper;
    mapper.setEnabledMethods(0);
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();

    QCOMPARE(mapper.status(), PortMapStatus::Disabled);
    QVERIFY(mapper.mappings().empty());
}

// A port change waiting for a restart: the sockets, and so we, are still on the old port.
void tst_PortMapper::advertisedPort_followsTheBoundPortNotThePreference()
{
    const uint16 oldTcp = thePrefs.port();
    const uint16 oldUdp = thePrefs.udpPort();
    thePrefs.setPort(5663);
    thePrefs.setUdpPort(5673);
    theApp.setListeningPorts(5600, 5610);
    const auto restore = qScopeGuard([oldTcp, oldUdp] {
        theApp.portMapper = nullptr;
        theApp.clearListeningPorts();
        thePrefs.setPort(oldTcp);
        thePrefs.setUdpPort(oldUdp);
    });
    QCOMPARE(theApp.advertisedTcpPort(), uint16(5600));
    QCOMPARE(theApp.advertisedUdpPort(), uint16(5610));
    QVERIFY(theApp.isOwnTcpPort(5600));
    QVERIFY(!theApp.isOwnTcpPort(5663));
    QTemporaryDir dir;
    kad::KadPrefs kadPrefs(dir.path());
    QCOMPARE(kadPrefs.internKadPort(), uint16(5610));

    // A router mapping still wins
    PortMapper mapper;
    auto backend = std::make_unique<FakeBackend>(PortMapMethod::Pcp);
    backend->setPortOffset(1000);
    backend->setExternalAddress(Address::fromString(QString::fromLatin1(kPublicIp)));
    mapper.addBackendForTest(std::move(backend));
    mapper.setDesiredMappings(defaultDesired());
    mapper.start();
    settle(mapper);
    theApp.portMapper = &mapper;
    QCOMPARE(theApp.advertisedTcpPort(), uint16(5662));   // 4662 + 1000
    QVERIFY(theApp.isOwnTcpPort(5600));   // the port we listen on stays ours
    theApp.portMapper = nullptr;

    // Client UDP off advertises none, whatever the preference says by now
    theApp.setListeningPorts(5600, 0);
    QCOMPARE(theApp.advertisedUdpPort(), uint16(0));

    // Nothing published: the preference
    theApp.clearListeningPorts();
    QCOMPARE(theApp.advertisedTcpPort(), uint16(5663));
    QCOMPARE(theApp.advertisedUdpPort(), uint16(5673));
}

QTEST_MAIN(tst_PortMapper)
#include "tst_PortMapper.moc"
