#include "pch.h"
/// @file Kademlia.cpp
/// @brief Main Kademlia DHT engine implementation.

#include "kademlia/Kademlia.h"
#include "net/BindAddress.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadClientSearcher.h"
#include "kademlia/KadContact.h"
#include "kademlia/KadMiscUtils.h"
#include "kademlia/KadDefines.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadIndexed.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/KadPointerRoute.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/KadUDPListener.h"
#include "app/AppContext.h"
#include "kademlia/KadStats.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/SharedFileList.h"
#include "net/natt/NatRendezvous.h"
#include "prefs/Preferences.h"
#include "ipfilter/IPFilter.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"
#include "utils/TimeUtils.h"

#include <QDir>
#include <QtEndian>

#include <algorithm>
#include <vector>


namespace eMule::kad {

// ---------------------------------------------------------------------------
// Static data
// ---------------------------------------------------------------------------

ContactList Kademlia::s_bootstrapList;
Kademlia* Kademlia::s_instance = nullptr;
eMule::IPFilter* Kademlia::s_ipFilter = nullptr;
eMule::ClientList* Kademlia::s_clientList = nullptr;
Kademlia::KadKeywordResultCallback Kademlia::s_keywordResultCb;
Kademlia::KadSourceResultCallback Kademlia::s_sourceResultCb;
Kademlia::KadNotesResultCallback Kademlia::s_notesResultCb;

// ---------------------------------------------------------------------------
// Public methods
// ---------------------------------------------------------------------------

Kademlia::Kademlia(QObject* parent)
    : QObject(parent)
{
    // Set the singleton at construction, not in start(), so Kademlia::instance()
    // is addressable for a manual connect (GUI/IPC) even before Kad is started —
    // matching MFC's always-addressable static CKademlia. The destructor clears
    // it. All external instance() callers already guard on isRunning()/
    // isConnected() (or null-check sub-objects), so a constructed-but-not-running
    // instance is safe; it is the same state left behind by stop().
    s_instance = this;
}

Kademlia::~Kademlia()
{
    if (m_running)
        stop();
    if (s_instance == this)
        s_instance = nullptr;
}

void Kademlia::start()
{
    start(nullptr);
}

void Kademlia::start(KadPrefs* prefs)
{
    if (m_running) {
        logKad(QStringLiteral("Kad: Already running"));
        return;
    }
    if (thePrefs.disableEd2k()) {
        logInfo(QStringLiteral("Kad not started: eD2K is disabled"));
        return;
    }
    if (!BindAddress::outboundAllowed()) {
        logWarning(QStringLiteral("Kad not started: %1").arg(BindAddress::current().reason));
        return;
    }

    setKadLogging(thePrefs.kadVerboseLog());
    logKad(QStringLiteral("Kad: Starting Kademlia"));

    if (prefs) {
        m_prefs = prefs;
        m_ownsPrefs = false;
    } else if (!m_prefs) {
        const QString cfgDir = !thePrefs.configDir().isEmpty()
            ? thePrefs.configDir() : QDir::tempPath();
        m_prefs = new KadPrefs(cfgDir);
        m_ownsPrefs = true;
    }

    // Create UDP listener — socket binding is done externally by CoreSession
    // via ClientUDPSocket (shared socket for both client and Kad traffic).
    m_udpListener = new KademliaUDPListener(this);

    // Create indexed storage
    // Persistent: loads what other nodes stored with us last time, saves it on stop.
    // Never the shared temp dir: index files left there would leak between runs.
    m_indexed = thePrefs.configDir().isEmpty() ? new Indexed(this)
                                               : new Indexed(thePrefs.configDir(), this);

    // s_instance is set in the constructor, so the zones created below can
    // already register via Kademlia::instance().

    // Create routing zone — use config directory for nodes.dat persistence
    const QString cfgDir = thePrefs.configDir();
    const QString nodesFile = (cfgDir.isEmpty() ? QDir::tempPath() : cfgDir)
        + QStringLiteral("/nodes.dat");
    m_routingZone = new RoutingZone(m_prefs->kadId(), nodesFile, this);
    m_prefs->setRoutingZone(m_routingZone);

    // Like Indexed, never the temp dir: a test run must not leave or read a store there.
    m_buddyStorePath = cfgDir.isEmpty() ? QString()
                                        : cfgDir + u'/' + QLatin1StringView(kBuddyStoreFileName);
    m_buddyStore = BuddyStore();
    if (!m_buddyStorePath.isEmpty())
        m_buddyStore.load(m_buddyStorePath, time(nullptr));
    // Not MFC: a node firewalled last time asks its remembered buddies right on connect
    m_sessionVerdict = BuddyStore::SessionVerdict::Unknown;
    m_askBuddiesOnConnect = m_buddyStore.lastSessionVerdict() == BuddyStore::SessionVerdict::Firewalled
                            && !m_buddyStore.entries().empty();

    // Initialize timers — matches MFC Kademlia.cpp Start()
    time_t now = time(nullptr);
    m_nextSearchJumpStart = now;
    m_nextSelfLookup = now + MIN2S(3);
    m_nextFirewallCheck = now + HR2S(1);
    m_firstFwCheck = true;
    m_tcpRecheckStart = 0;
    m_fwProbeRounds = 0;
    m_nextFindBuddy = now + MIN2S(5);   // MFC Kademlia.cpp:125
    m_statusUpdate = now + SEC(60);
    m_bigTimer = now;  // MFC: m_tBigTimer = tNow (per-zone timers gate first fire)
    m_consolidate = now + MIN2S(45);
    m_externPortLookup = now;
    // Zero, not `now` — MFC Kademlia.cpp:131. This is a "last bootstrap attempt"
    // stamp, and stamping it at startup arms both rate limits against us during the
    // one window where bootstrapping matters most: process() step 1 would wait 2-15s
    // before probing the bootstrap list, and bootstrap() would ignore every peer that
    // advertises a Kad port in the first 10 seconds.
    m_bootstrap = 0;
    m_netWatch = NetworkWatch(now);
    m_lastProcess = 0;
    m_catchUpUntil = 0;

    // Start process timer (1-second interval)
    m_processTimer = new QTimer(this);
    m_processTimer->setInterval(1000);
    connect(m_processTimer, &QTimer::timeout, this, &Kademlia::process);
    m_processTimer->start();

    m_running = true;
    m_lastFirewallState = kFirewallStateUnknown;
    // We are actively bootstrapping only if readFile queued shipped bootstrap
    // contacts to probe (fresh install). A normal saved nodes.dat populates the
    // routing table directly and connects via the HELLO flow, so bootstrapping
    // stays false and step 1 never logs a spurious "bootstrap failed".
    m_bootstrapping = !s_bootstrapList.empty();
    UDPFirewallTester::reset();

    emit started();
    logKad(QStringLiteral("Kad: Started with ID %1").arg(m_prefs->kadId().toHexString()));
}

void Kademlia::stop()
{
    if (!m_running)
        return;

    flushKadTally(true);
    logKad(QStringLiteral("Kad: Stopping Kademlia"));

    m_running = false;
    m_bootstrapping = false;
    if (m_netWatch.isOffline()) {
        m_netWatch.reset(time(nullptr));
        emit networkOfflineChanged(false);
    }
    // Note: s_instance intentionally NOT cleared here — the object still
    // exists, just isn't running.  Cleared in the destructor so that
    // handleBootstrapKad can call start() on a stopped instance.

    // Stop timer
    if (m_processTimer) {
        m_processTimer->stop();
        delete m_processTimer;
        m_processTimer = nullptr;
    }

    m_statsTick = {};

    // Stop all searches
    SearchManager::stopAllSearches();
    PointerRoute::clear();   // after: stopped lookups report misses into it

    // Clear zone events before deleting routing zones.
    // MFC: m_mapEvents.clear() in Stop().
    m_zoneEvents.clear();

    // no final verdict this session: keep the last one
    if (m_sessionVerdict != BuddyStore::SessionVerdict::Unknown)
        m_buddyStore.setLastSessionVerdict(m_sessionVerdict);
    if (!m_buddyStorePath.isEmpty())
        m_buddyStore.save(m_buddyStorePath, time(nullptr));

    // Clean up components (reverse order of creation)
    delete m_routingZone;
    m_routingZone = nullptr;

    delete m_indexed;
    m_indexed = nullptr;

    delete m_udpListener;
    m_udpListener = nullptr;

    // Delete prefs only if we created them internally.
    if (m_ownsPrefs) {
        delete m_prefs;
        m_prefs = nullptr;
        m_ownsPrefs = false;
    }

    m_safeKad.shutdownCleanup();
    m_fastKad.shutdownCleanup();

    UDPFirewallTester::reset();

    // Clear bootstrap list
    for (auto* c : s_bootstrapList)
        delete c;
    s_bootstrapList.clear();

    emit stopped();
    logKad(QStringLiteral("Kad: Stopped"));
}

bool Kademlia::isConnected() const
{
    return m_running && m_prefs && m_prefs->hasHadContact();
}

bool Kademlia::isKadReady() const
{
    return isConnected()
        && m_udpListener
        && m_udpListener->totalHellosReceived() >= kMinPacketsForReady;
}

bool Kademlia::isFirewalled() const
{
    if (!m_running || !m_prefs)
        return true;
    if (shouldSkipFirewallChecks())
        return false;
    if (!m_prefs->firewalled())
        return false;
    // Not MFC: last cycle was open and the acks of this one may still come.
    return m_prefs->lastFirewallState() || m_prefs->recheckIP()
           || m_prefs->recheckSettled(kFwAckDisplayGrace);
}

bool Kademlia::isFirewalledVerified() const
{
    // The 4th FIREWALLED_RES ends the recheck, but the TCP connect-backs and their
    // acks trail it: firewalled() reads true until 2 acks arrive. Not verified before
    // they had time, or a reachable node shows as firewalled for a moment.
    static constexpr time_t kAckGraceSecs = 90;
    return m_running && m_prefs && isFirewalled() && m_prefs->recheckSettled(kAckGraceSecs);
}

bool Kademlia::isBuddyMissing() const
{
    return isConnected() && m_sessionVerdict == BuddyStore::SessionVerdict::Firewalled
        && isFirewalled() && !UDPFirewallTester::isOpenAndVerified()
        && theApp.clientList && theApp.clientList->buddyStatus() != BuddyStatus::Connected;
}

RecheckFirewallResult Kademlia::recheckFirewalled()
{
    return runFirewallCheck(false);
}

uint32 Kademlia::getKademliaUsers(bool newMethod) const
{
    if (!m_running || !m_prefs)
        return 0;
    if (newMethod)
        return calculateKadUsersNew();
    return m_prefs->kademliaUsers();
}

// Helpers returning the currently running searches per type.
// For total stored counts per type at our node see Indexed class.

uint32 Kademlia::getKademliaFiles() const
{
    if (!m_running || !m_prefs)
        return 0;
    return m_prefs->kademliaFiles();
}

uint32 Kademlia::getTotalStoreKey() const
{
    return m_prefs ? m_prefs->totalStoreKey() : 0;
}

uint32 Kademlia::getTotalStoreSrc() const
{
    return m_prefs ? m_prefs->totalStoreSrc() : 0;
}

uint32 Kademlia::getTotalStoreNotes() const
{
    return m_prefs ? m_prefs->totalStoreNotes() : 0;
}

uint32 Kademlia::getTotalFile() const
{
    return m_prefs ? m_prefs->totalFile() : 0;
}

bool Kademlia::getPublish() const
{
    return m_prefs && m_prefs->publish();
}

uint32 Kademlia::getIPAddress() const
{
    return m_prefs ? m_prefs->ipAddress() : 0;
}

uint32 Kademlia::getConfirmedIPAddress() const
{
    return m_prefs ? m_prefs->confirmedIPAddress() : 0;
}

void Kademlia::bootstrap(uint32 ip, uint16 port)
{
    // Skip if already connected, and rate-limit to one manual bootstrap per 10 s
    // so repeated GUI/DNS triggers can't hammer a node. MFC Kademlia.cpp:393-407.
    const time_t now = time(nullptr);
    if (isConnected() || now < m_bootstrap + SEC(10))
        return;
    m_bootstrap = now;
    m_bootstrapping = true;
    if (m_udpListener)
        m_udpListener->bootstrap(ip, port);
}

void Kademlia::bootstrap(const QString& host, uint16 port)
{
    const time_t now = time(nullptr);
    if (isConnected() || now < m_bootstrap + SEC(10))
        return;
    m_bootstrap = now;
    m_bootstrapping = true;
    if (m_udpListener)
        m_udpListener->bootstrap(host, port);
}

void Kademlia::processPacket(const uint8* data, uint32 len, uint32 ip, uint16 port,
                              bool validReceiverKey, const KadUDPKey& senderKey,
                              bool receiverKeySent)
{
    if (m_udpListener)
        m_udpListener->processPacket(data, len, ip, port, validReceiverKey, senderKey,
                                     receiverKeySent);
}

void Kademlia::notePacketReceived(uint32 ip)
{
    if (!m_running)
        return;
    const time_t now = time(nullptr);
    if (m_netWatch.packetReceived(ip, now) == NetworkWatch::Event::BackOnline) {
        startCatchUp(now, QStringLiteral("network back"));
        scheduleFirewallRecheck(now);
        emit networkOfflineChanged(false);
    }
}

void Kademlia::noteRequestSent(uint32 ip)
{
    if (m_running)
        m_netWatch.requestSent(ip, time(nullptr));
}

void Kademlia::onAddressChanged()
{
    if (!m_running)
        return;
    const time_t now = time(nullptr);
    startCatchUp(now, QStringLiteral("external IP changed"));
    // new address = new NAT mapping: the old verdict says nothing about it
    scheduleFirewallRecheck(now);
    // source records name the IP the publish came from: the stored ones point at the old
    // address, so all are due again now (keyword/notes records carry no IP). Not in MFC
    // or aMule (aMule does it for IPv6 only); the publish budget spreads them.
    if (theApp.sharedFileList) {
        theApp.sharedFileList->kadIPv4Changed();
        logKad(QStringLiteral("Kad: external IPv4 changed, republishing sources"));
    }
}

void Kademlia::addEvent(RoutingZone* zone)
{
    if (zone)
        m_zoneEvents.insert(zone);
}

void Kademlia::removeEvent(RoutingZone* zone)
{
    if (zone)
        m_zoneEvents.erase(zone);
}

void Kademlia::storeClosestDistance(const UInt128& distance)
{
    // Store a per-probe user-count *estimate*, not the raw distance: an evenly
    // distributed keyspace means the closest node's distance implies how full the
    // space is (users ≈ (2^32 / distance) / 2). Dedup and cap at 100. The old code
    // stored the raw distance chunk, which calculateKadUsersNew can't average into
    // a count. MFC StatsAddClosestDistance, Kademlia.cpp:533-542.
    const uint32 chunk = distance.get32BitChunk(0);
    if (chunk > 0) {
        const uint32 estimate = (0xFFFFFFFFu / chunk) / 2;
        if (std::find(m_statsEstUsersProbes.begin(), m_statsEstUsersProbes.end(), estimate)
            == m_statsEstUsersProbes.end())
            m_statsEstUsersProbes.push_front(estimate);
    }
    while (m_statsEstUsersProbes.size() > 100)
        m_statsEstUsersProbes.pop_back();
}

bool Kademlia::isRunningInLANMode() const
{
    // MFC: CKademlia::IsRunningInLANMode() — cached check every 10 seconds.
    // If FilterLANIPs is on, LAN mode is never active (LAN contacts are rejected).
    if (thePrefs.filterLANIPs() || !m_running || !m_routingZone)
        return false;

    time_t now = time(nullptr);
    if (now >= m_lanModeCheck + 10) {
        // const_cast: MFC uses mutable statics; we cache in mutable-equivalent members.
        auto* self = const_cast<Kademlia*>(this);
        self->m_lanModeCheck = now;
        uint32 count = m_routingZone->getNumContacts();
        // Limit to 256 nodes — larger networks are not small home LANs
        if (count == 0 || count > 256) {
            self->m_lanMode = false;
        } else {
            if (m_routingZone->hasOnlyLANNodes()) {
                if (!m_lanMode) {
                    self->m_lanMode = true;
                    logKad(QStringLiteral("Kad: Activating LAN Mode"));
                }
            } else if (m_lanMode) {
                self->m_lanMode = false;
                logKad(QStringLiteral("Kad: Deactivating LAN Mode"));
            }
        }
    }
    return m_lanMode;
}

bool Kademlia::shouldSkipFirewallChecks()
{
    return thePrefs.skipFirewalledChecksInLanMode()
        && instance() && instance()->isRunningInLANMode();
}

bool Kademlia::maySearchBuddy()
{
    // hasDataPath(): the QUIC transport runs, or the IPv6 handoff can carry the link
    return !thePrefs.cryptLayerRequired()
        || (thePrefs.natTraversal() && natt::NatRendezvous::hasDataPath());
}

UInt128 Kademlia::buddySearchTarget(const UInt128& kadId, uint32 searchesWithoutBuddy)
{
    UInt128 target(true);
    if (searchesWithoutBuddy == 0)
        target.xorWith(kadId);      // MFC: CUInt128(true).Xor(GetKadID())
    else
        target.setValueRandom();
    return target;
}

bool Kademlia::findNodeIDByIP(KadClientSearcher& requester, uint32 ip, uint16 tcpPort, uint16 udpPort)
{
    if (!m_udpListener)
        return false;

    // Check routing table first for an immediate result.
    // Matches MFC Kademlia.cpp: GetRoutingZone()->GetContact(ntohl(dwIP), nTCPPort, true).
    // In the Qt port, IPs are already in host byte order throughout.
    if (m_routingZone) {
        if (auto* contact = m_routingZone->getContact(ip, tcpPort, true)) {
            uint8 nodeIDBytes[16];
            contact->getClientID().toByteArray(nodeIDBytes);
            requester.kadSearchNodeIDByIPResult(KadClientSearchResult::Succeeded, nodeIDBytes);
            return true;
        }
    }

    return m_udpListener->findNodeIDByIP(&requester, ip, tcpPort, udpPort);
}

bool Kademlia::findIPByNodeID(KadClientSearcher& requester, const uint8* nodeID)
{
    if (!m_running)
        return false;

    UInt128 target;
    target.setValueBE(nodeID);
    return SearchManager::findNodeSpecial(target, &requester);
}

void Kademlia::cancelClientSearch(const KadClientSearcher& requester)
{
    if (m_udpListener)
        m_udpListener->expireClientSearch(&requester);
    SearchManager::cancelNodeSpecial(&requester);
}

void Kademlia::setIPFilter(eMule::IPFilter* filter)
{
    s_ipFilter = filter;
}

// ---------------------------------------------------------------------------
// Private methods
// ---------------------------------------------------------------------------

void Kademlia::process()
{
    if (!m_running)
        return;

    flushKadTally();

    time_t now = time(nullptr);

    // Own network down (not MFC). A tick far behind = machine slept: the table is
    // stale and the network may still be coming up, so start a fresh silence
    // window and recheck everything.
    // Idea: add up short sleeps too (macOS dark wake: many naps < kSleepGap, never seen
    // here) and recheck the firewall once awake. Discarded for now to avoid overhead.
    if (m_lastProcess != 0 && now - m_lastProcess > static_cast<time_t>(kSleepGap)) {
        m_netWatch.reset(now);
        startCatchUp(now, QStringLiteral("resumed after %1 s pause").arg(now - m_lastProcess));
        // Not MFC: router may have dropped the port mapping or handed a new IP while
        // asleep; the pre-sleep verdict otherwise stood for up to an hour (report 35).
        scheduleFirewallRecheck(now);
    }
    m_lastProcess = now;
    m_netWatch.setLanMode(isRunningInLANMode());
    if (m_netWatch.update(now) == NetworkWatch::Event::WentOffline)
        enterOffline(now);

    countSessionStats();

    // Expire index entries on a clock, not only when somebody searches the index.
    if (m_indexed)
        m_indexed->clean();

    // Held type 7 + bpv records: retry the pointer lookup once a miss expired (not MFC)
    PointerRoute::process();

    // 1. Bootstrap — while not yet connected, probe the shipped bootstrap list one
    //    contact at a time: one per 15 s, or every 2 s while the routing table is
    //    still empty. Log a failure once the list is exhausted without connecting.
    //    The port previously paced this at one per second and stopped silently.
    //    MFC Kademlia.cpp:287-301.
    if (!isConnected()
        && (now >= m_bootstrap + SEC(15)
            || ((m_routingZone ? m_routingZone->getNumContacts() : 0) == 0
                && now >= m_bootstrap + SEC(2))))
    {
        if (!s_bootstrapList.empty()) {
            Contact* bc = s_bootstrapList.front();
            s_bootstrapList.pop_front();
            m_bootstrap = now;
            m_bootstrapping = true;
            if (m_udpListener) {
                // Obfuscate with the contact's KadID. MFC Kademlia.cpp:293-294.
                const UInt128 targetID(bc->getClientID());
                m_udpListener->bootstrap(bc->address().toUint32(), bc->getUDPPort(),
                                         bc->getVersion(), &targetID);
            }
            delete bc;
        } else if (m_bootstrapping) {
            m_bootstrapping = false;
            logKad(QStringLiteral("Kad: bootstrap failed — no more bootstrap contacts to try"));
        }
    }

    // Every tick: the store caps in SharedFileList::publish() read these counters.
    // MFC Kademlia.cpp:202.
    SearchManager::updateStats();

    // 2. Status update (every 60 seconds)
    if (now >= m_statusUpdate) {
        m_statusUpdate = now + SEC(60);

        if (m_prefs && m_routingZone) {
            // Take the MAX estimate over all leaf zones (estimateCount() returns 0
            // for non-leaf zones now). In LAN mode use the real contact count, since
            // the density estimator is meant for large networks. Calling it on the
            // root — as before — returned 0 once the tree had split. MFC Kademlia.cpp:243-250.
            const bool lan = isRunningInLANMode();
            uint32 users = 0;
            for (auto* zone : m_zoneEvents) {
                const uint32 t = lan ? zone->getNumContacts() : zone->estimateCount();
                if (t > users)
                    users = t;
            }
            if (m_zoneEvents.empty())
                users = lan ? m_routingZone->getNumContacts() : m_routingZone->estimateCount();
            m_prefs->setKademliaUsers(users);
            if (m_indexed)
                m_prefs->setKademliaFiles(m_indexed->getFileKeyCount());
            emit statsUpdated(users, m_prefs->kademliaFiles());
        }
    }

    // 3. Search jumpstart (every second)
    if (now >= m_nextSearchJumpStart) {
        m_nextSearchJumpStart = now + kSearchJumpstart;
        SearchManager::jumpStart();
    }

    // 4. Self-lookup for routing table refresh (every 4 hours, first at +3min)
    if (now >= m_nextSelfLookup && m_prefs) {
        m_nextSelfLookup = now + HR2S(4);
        SearchManager::findNode(m_prefs->kadId(), true);
    }

    // 5. Firewall recheck (hourly, matching MFC Kademlia.cpp:216-217)
    //    Also triggers UDPFirewallTester::connected() which starts the
    //    NodeFwCheckUDP search if needed.  connected() has its own guard
    //    (!s_nodeSearchStarted && isFWCheckUDPRunning()).
    // Not MFC: open until now and a recheck got too few acks. Four nodes that could not
    // dial back (NAT, busy, crypto) are no proof: ask others once, not in an hour.
    // The reset makes lastFirewallState() firewalled, so this cannot repeat.
    if (isFirewalledVerified() && !m_prefs->lastFirewallState()) {
        logKad(QStringLiteral("Kad: TCP recheck lost the open verdict — checking once more"));
        m_nextFirewallCheck = now;
    }
    if (now >= m_nextFirewallCheck) {
        // Back off here rather than relying on recheckFirewalled() to advance
        // the timer: it only does so on the success path, so a rejected check
        // (LAN mode, or one already running) would re-fire on every tick.
        m_nextFirewallCheck = now + HR2S(1);
        // The HELLOs since start already ran a TCP check: keep it if it found us open
        (void)runFirewallCheck(m_firstFwCheck);
        UDPFirewallTester::connected();
    }

    // 5a. Keep the UDP check moving: free silent testers, refill the pool. Not MFC.
    if (isConnected() && !shouldSkipFirewallChecks())
        UDPFirewallTester::process(static_cast<uint32>(now));

    // 5b. Keep the TCP recheck fed until its 4 answers are in. Not MFC.
    if (m_fwProbeRounds > 0 && now >= m_nextFwProbe) {
        if (m_prefs && m_prefs->recheckIP() && !shouldSkipFirewallChecks())
            probeFirewall(now);
        else
            m_fwProbeRounds = 0;
    }

    // 6. Find buddy — set the one-shot flag on the timer; the actual search
    //    only fires below if we are firewalled and have no buddy.
    //    Matches MFC Kademlia.cpp:227-229 + ClientList.cpp:592-610, but retries
    //    every 10 min (MFC: 20) — see docs/protocol/kad-buddy-search.md.
    if (now >= m_nextFindBuddy && m_prefs) {
        m_prefs->setFindBuddy(true);
        m_nextFindBuddy = now + MIN2S(10);
    }

    // 6b. Consume the flag and start a buddy search if we actually need one:
    //     only when TCP firewalled without a proven direct UDP callback, no buddy,
    //     and Kad connected. Not MFC: unverified UDP counts as needing one, the
    //     test the source publish already applies (MFC ClientList.cpp:592 skips it).
    const bool needsBuddy = m_prefs && isConnected()
        && isFirewalled() && !UDPFirewallTester::isOpenAndVerified();
    if (!needsBuddy
        || (theApp.clientList && theApp.clientList->buddyStatus() == BuddyStatus::Connected))
    {
        // next buddy loss starts again with the MFC-style search
        m_buddySearchesWithoutBuddy = 0;
    }
    // Not MFC: firewalled last session, so likely again. Ask the remembered buddies now
    // rather than at the first buddy search (+5 min). Dropped once we turn out open.
    updateSessionVerdict();
    notifyFirewallStateChange();
    if (m_askBuddiesOnConnect && m_sessionVerdict == BuddyStore::SessionVerdict::Open)
        m_askBuddiesOnConnect = false;
    if (m_askBuddiesOnConnect && needsBuddy && maySearchBuddy()
        && theApp.clientList && theApp.clientList->buddyStatus() == BuddyStatus::None)
    {
        m_askBuddiesOnConnect = false;
        logKad(QStringLiteral("Kad: firewalled last session — asking remembered buddies on connect"));
        askRememberedBuddies(now, /*ignoreReask*/ true);
    }

    if (needsBuddy) {
        if (theApp.clientList && theApp.clientList->buddyStatus() == BuddyStatus::None
            && m_prefs->findBuddy() && maySearchBuddy())
        {
            // Buddy callbacks don't support obfuscation, so under RequireCrypt only
            // a NAT-T rendezvous makes a buddy useful (maySearchBuddy). Evaluated after
            // findBuddy() so the one-shot flag is still consumed each cycle.
            // MFC ClientList.cpp:599 skips under RequireCrypt.
            // First search: target = ~kadID as MFC. Later ones walk to a random
            // target — free buddy slots are rare and the same neighbours stay full.
            const bool randomTarget = m_buddySearchesWithoutBuddy > 0;
            const UInt128 target = buddySearchTarget(m_prefs->kadId(),
                                                     m_buddySearchesWithoutBuddy);
            // prepareLookup(start=true) already runs it
            auto* search = SearchManager::prepareLookup(SearchType::FindBuddy,
                                                         true, target);
            if (search) {
                ++m_buddySearchesWithoutBuddy;
                logKad(randomTarget
                           ? QStringLiteral("Kad: Initiated buddy search (random target)")
                           : QStringLiteral("Kad: Initiated buddy search"));
                askRememberedBuddies(now);
            } else {
                // Search ID already in use — re-set the flag for next cycle
                m_prefs->setFindBuddy(true);
            }
        }
    }

    // 7. Consolidate routing table
    if (now >= m_consolidate && m_routingZone) {
        m_consolidate = now + MIN2S(45);
        m_routingZone->consolidate();
    }

    // 7b. Zone maintenance — iterate leaf zones (matches MFC Process() zone loop).
    //     BigTimer: global gate kBigTimerGlobal (10s), per-zone kBigTimerPerZone (1hr).
    //     SmallTimer: per-zone kSmallTimerInterval (1min).
    //     Extra OR: fire early when 15+ min since last contact (disconnect at 20 min).
    const time_t lastContact = m_prefs ? m_prefs->lastContact() : 0;
    for (auto* zone : m_zoneEvents) {
        if (now >= m_bigTimer
            && (now >= zone->nextBigTimer()
                || (lastContact && now >= lastContact + KADEMLIADISCONNECTDELAY - MIN2S(5)))
            && zone->onBigTimer())
        {
            zone->setNextBigTimer(now + kBigTimerPerZone);
            m_bigTimer = now + kBigTimerGlobal;
        }
        if (now >= zone->nextSmallTimer()) {
            zone->onSmallTimer(m_netWatch.isOffline());
            zone->setNextSmallTimer(now + (now < m_catchUpUntil ? kCatchUpSmallTimer
                                                                : kSmallTimerInterval));
        }
    }

    // 8. External-Kad-port discovery — while the UDP firewall check is running and
    //    we don't yet know our external Kad port, PING a random v6+ contact every
    //    15 s. Its PONG reports the port we appear to send from, which NATed users
    //    need to learn (else wrong firewall status + wrong published port). The
    //    port previously only polled the getter and rescheduled +1h, sending no
    //    ping. MFC Kademlia.cpp:231-241.
    if (now >= m_externPortLookup && m_prefs
        && UDPFirewallTester::isFWCheckUDPRunning()
        && m_prefs->findExternKadPort(false))
    {
        if (m_routingZone && m_udpListener) {
            if (auto* c = m_routingZone->getRandomContact(3, KADEMLIA_VERSION6_49aBETA)) {
                UInt128 targetID = c->getClientID();
                m_udpListener->sendNullPacket(KADEMLIA2_PING, c->address().toUint32(),
                                              c->getUDPPort(), c->getUDPKey(), &targetID);
            }
        }
        m_externPortLookup = now + SEC(15);
    }

    // 9. Connection state — detect not-connected → connected transition.
    //    Don't gate on m_bootstrapping: it goes false in step 1 (bootstrap
    //    list empty, contacts > 0) before any HELLO_RES sets lastContact.
    const bool nowConnected = m_prefs && m_prefs->hasHadContact();
    if (nowConnected != m_wasConnected) {
        m_wasConnected = nowConnected;
        if (nowConnected) {
            m_bootstrapping = false;
            const uint32 numContacts = m_routingZone ? m_routingZone->getNumContacts() : 0;
            logKad(QStringLiteral("Kad: Bootstrap complete — connected to the network (%1 nodes in routing table)")
                       .arg(numContacts));
            // Trigger first firewall check 10s after connect so the
            // NodeFwCheckUDP search isn't the very first search (ID=1).
            m_nextFirewallCheck = now + SEC(10);
            // In LAN mode, start self-lookup sooner (30s vs 3min) since
            // the network is small and populates quickly.
            if (isRunningInLANMode())
                m_nextSelfLookup = now + SEC(30);
            emit connected();
        } else {
            // MFC stops Kad here for good (UploadQueue.cpp:916); a daemon has nobody
            // to restart it, so keep running and only report the loss.
            logKad(QStringLiteral("Kad: no contact for %1 minutes — connection lost")
                       .arg(KADEMLIADISCONNECTDELAY / 60));
            m_firstFwCheck = false;   // a verdict from before the loss is stale
            emit disconnected();
        }
    }

    // 10. Expire timed-out findNodeIDByIP requests so their Timeout callback
    //     actually fires. Only one comparison in the common (empty) case, so no
    //     dedicated timer is needed. MFC Kademlia.cpp:303-304.
    if (m_udpListener)
        m_udpListener->expireClientSearch();
}

void Kademlia::enterOffline(time_t now)
{
    const time_t since = m_netWatch.silenceSince();
    logKad(QStringLiteral("Kad: no answer for %1 s from %2+ networks — own network down, "
                          "contacts kept until it is back")
               .arg(now - since).arg(kOfflineSites));
    for (auto* zone : m_zoneEvents)
        zone->voidChecksSince(since);
    m_catchUpUntil = 0;
    emit networkOfflineChanged(true);
}

RecheckFirewallResult Kademlia::runFirewallCheck(bool keepOpen)
{
    if (!m_running || !m_prefs)
        return RecheckFirewallResult::NotRunning;
    // LAN mode only blocks the check when the user asked to skip it
    if (shouldSkipFirewallChecks())
        return RecheckFirewallResult::LanMode;

    // Only one NodeFwCheckUDP lookup at a time — each one queries 11 contacts,
    // so an unguarded "Recheck Firewall" button stacks them up. The guard clears
    // itself: jumpStart() reaps the lookup after kSearchNodeLifetime.
    // The TCP part below still runs: it has no lookup to stack.
    const bool udpRunning = SearchManager::isNodeFWCheckUDPSearchActive();
    if (udpRunning)
        logKad(QStringLiteral("Kad: UDP firewall check already running — not restarted"));

    // Stop any pending buddy search and force a firewall re-check.
    // Matches MFC Kademlia.cpp:409-426.
    const auto now = static_cast<time_t>(time(nullptr));
    m_prefs->setFindBuddy(false);
    m_firstFwCheck = false;
    // Not MFC: a TCP recheck still collecting answers keeps its counts. A second
    // click reset them and threw away the TCP ACKs already in (report 35).
    const bool restart = !m_prefs->recheckIP() || m_tcpRecheckStart == 0
        || now - m_tcpRecheckStart >= static_cast<time_t>(kFwRecheckHold);
    if (keepOpen && !m_prefs->firewalled()) {
        logKad(QStringLiteral("Kad: TCP already confirmed open — kept"));
    } else if (restart) {
        m_prefs->setRecheckIP();
        // else the nodes asked again within 180 s are refused and the new count stays 0
        if (theApp.clientList)
            theApp.clientList->resetKadFirewallAcks();
        m_tcpRecheckStart = now;
    } else {
        logKad(QStringLiteral("Kad: TCP firewall recheck still running — kept, asking more nodes"));
    }
    if (!udpRunning)
        UDPFirewallTester::reCheckFirewallUDP(false);
    // Nothing to ask while the answers are in: HELLO_RES sends no FIREWALLED_REQ then
    m_fwProbeRounds = m_prefs->recheckIP() ? kFwProbeRounds : 0;
    if (m_fwProbeRounds > 0)
        probeFirewall(now);

    // Delay the next buddy search to at least 5 min so the firewall recheck has
    // time to complete and we don't start a buddy search based on stale
    // firewalled status. MFC Kademlia.cpp:422-423.
    if (m_nextFindBuddy < now + MIN2S(5))
        m_nextFindBuddy = now + MIN2S(5);
    m_nextFirewallCheck = now + HR2S(1);
    return udpRunning ? RecheckFirewallResult::AlreadyRunning : RecheckFirewallResult::Started;
}

void Kademlia::scheduleFirewallRecheck(time_t now)
{
    const time_t at = now + static_cast<time_t>(kFwRecheckAfterWake);
    if (m_nextFirewallCheck > at)
        m_nextFirewallCheck = at;
    // a recheck from before the pause is stale: let the new one reset it
    m_tcpRecheckStart = 0;
    m_firstFwCheck = false;
}

void Kademlia::probeFirewall(time_t now)
{
    m_nextFwProbe = now + static_cast<time_t>(kFwProbeInterval);
    if (m_fwProbeRounds > 0)
        --m_fwProbeRounds;
    if (!m_routingZone || !m_udpListener || !isConnected())
        return;

    // Keyed HELLO (v6+) like the routine ones; answered HELLO_RES sends the
    // FIREWALLED_REQ (KadUDPListener). Type <= 2: answered before, likely alive.
    std::set<uint32> asked;
    for (uint32 tries = 0; asked.size() < kFwProbeHellos && tries < kFwProbeHellos * 4; ++tries) {
        Contact* c = m_routingZone->getRandomContact(2, KADEMLIA_VERSION6_49aBETA);
        if (!c)
            break;
        const uint32 ip = c->address().toUint32();
        if (ip == 0 || asked.contains(ip))
            continue;
        // Fresh witnesses first: not the ones just asked, unless the table has no others
        if (tries < kFwProbeHellos * 2 && theApp.clientList
            && theApp.clientList->isKadFirewallCheckIP(qToBigEndian(ip)))
            continue;
        asked.insert(ip);
        const UInt128 contactID = c->getClientID();
        m_udpListener->sendMyDetails(KADEMLIA2_HELLO_REQ, ip, c->getUDPPort(),
                                     c->getVersion(), c->getUDPKey(), &contactID, false);
    }
    logKad(QStringLiteral("Kad: firewall recheck — HELLO to %1 nodes, %2 rounds left")
               .arg(asked.size()).arg(m_fwProbeRounds));
}

void Kademlia::startCatchUp(time_t now, const QString& why)
{
    logKad(QStringLiteral("Kad: %1 — rechecking all contacts within %2 min")
               .arg(argStr(why), argStr(kCatchUpSpread / 60)));
    m_catchUpUntil = now + kCatchUpSpread;
    const auto zones = static_cast<uint32>(m_zoneEvents.size());
    uint32 i = 0;
    for (auto* zone : m_zoneEvents) {
        zone->markRecheckAll(now);
        // spread over the window; the 10 s global big-timer gate paces them further
        zone->setNextBigTimer(now + (zones ? i * kCatchUpSpread / zones : 0));
        zone->setNextSmallTimer(now + i % kCatchUpSmallTimer);
        ++i;
    }
}

uint32 Kademlia::calculateKadUsersNew() const
{
    // Median-of-probes user count: average the closest-node estimates gathered
    // from lookups, trimming the top and bottom 1/6 to shed spikes, then apply the
    // firewalled inflation. Needs ≥10 samples. The port previously just aliased
    // estimateCount() here, dropping this algorithm entirely. MFC Kademlia.cpp:544-613.
    if (m_statsEstUsersProbes.size() < 10)
        return 0;

    std::vector<uint32> sorted(m_statsEstUsersProbes.begin(), m_statsEstUsersProbes.end());
    std::sort(sorted.begin(), sorted.end());

    const size_t cut = sorted.size() / 6;
    if (sorted.size() <= 2 * cut)
        return 0;
    uint64 sum = 0;
    size_t count = 0;
    for (size_t i = cut; i + cut < sorted.size(); ++i) {
        sum += sorted[i];
        ++count;
    }
    if (count == 0)
        return 0;
    const uint64 median = sum / count;

    float fwModify = 1.20f;
    if (m_prefs)
        fwModify = m_prefs->statsFirewalledModifyTotal();

    return static_cast<uint32>(static_cast<double>(median) * fwModify);
}

void Kademlia::countSessionStats()
{
    using namespace std::chrono;

    // Connected time is the sum of the ticks spent connected. A tick that took
    // far longer than the timer (system sleep) is not time on the network.
    const auto tick = steady_clock::now();
    if (!isConnected()) {
        m_statsTick = {};
    } else {
        if (m_statsTick != steady_clock::time_point{}) {
            const auto elapsed = duration_cast<milliseconds>(tick - m_statsTick);
            if (elapsed < seconds(10))
                countKad(&KadCounters::connectedMs, static_cast<uint64>(elapsed.count()));
        }
        m_statsTick = tick;
    }

    if (m_routingZone)
        raiseKad(&KadCounters::peakContacts, m_routingZone->getNumContacts());
}

void Kademlia::askRememberedBuddies(time_t now, bool ignoreReask)
{
    if (!m_udpListener)
        return;
    // A node whose buddy link failed lately is not asked (ClientList::isFailedBuddyCandidate)
    const auto due = m_buddyStore.takeDue(now, ignoreReask, [](uint32 ip) {
        return s_clientList && s_clientList->isFailedBuddyCandidate(ip);
    });
    if (due.empty())
        return;

    logKad(QStringLiteral("Kad: asking %1 remembered buddies").arg(due.size()));
    for (const auto& e : due) {
        if (s_clientList && s_clientList->isBannedClient(Address::fromHostOrder(e.ip)))
            continue;
        // A routing table contact carries the current UDP key and ID; else the stored ID.
        const Contact* contact = m_routingZone ? m_routingZone->getContact(e.ip, e.udpPort, false)
                                               : nullptr;
        const UInt128 kadId = contact ? contact->getClientID() : e.kadId;
        m_udpListener->sendFindBuddyReq(e.ip, e.udpPort,
                                        contact ? contact->getUDPKey() : KadUDPKey(0),
                                        kadId == 0 ? nullptr : &kadId);
        logKad(QStringLiteral("Kad: FINDBUDDY_REQ → %1:%2 (remembered)")
                   .arg(ipToString(e.ip)).arg(e.udpPort));
    }
}

void Kademlia::sendBuddyRefresh(const UpDownClient& buddy, bool onDemand)
{
    if (!m_running || !m_udpListener || !isConnected())
        return;
    const Address& addr = buddy.connectAddress();
    const uint16 port = buddy.kadPort() != 0 ? buddy.kadPort() : buddy.udpPort();
    if (!addr.isIPv4() || port == 0)
        return;
    const uint32 ip = addr.toUint32();
    // Counts the FINDBUDDY_REQ that found the buddy, and the ping's refresh too
    if (const uint64 last = m_udpListener->lastFindBuddyReqTick(ip);
        last != 0 && getTickCount() - last < kBuddyRefreshGapMs)
        return;
    // The buddy takes it as a refresh only with a valid receiver key. Its FINDBUDDY_RES
    // key first, the routing table contact's else.
    const Contact* contact = m_routingZone ? m_routingZone->getContact(ip, port, false) : nullptr;
    KadUDPKey key = m_udpListener->buddyOfferKey(ip, port);
    if (key.isEmpty() && contact)
        key = contact->getUDPKey();
    UInt128 kadId = contact ? contact->getClientID() : UInt128();
    if (kadId == 0) {
        const auto& entries = m_buddyStore.entries();
        const auto it = std::ranges::find_if(entries, [&](const BuddyStore::Entry& e) {
            return e.ip == ip && e.udpPort == port;
        });
        if (it != entries.end())
            kadId = it->kadId;
    }
    if (kadId == 0 || key.isEmpty()) {
        logKad(QStringLiteral("Kad: buddy refresh → %1:%2 skipped, %3 unknown")
                   .arg(argStr(ipToString(ip)), argStr(port),
                        argStr(kadId == 0 ? QStringLiteral("Kad ID") : QStringLiteral("receiver key"))));
        return;
    }
    // Only our own buddy gets the block, for the requesters it hints to (natt-rendezvous.md)
    m_udpListener->sendFindBuddyReq(ip, port, key, &kadId,
                                    theApp.natRendezvous ? theApp.natRendezvous->ownServedBlock() : QByteArray());
    logKad(QStringLiteral("Kad: buddy refresh → %1:%2%3")
               .arg(argStr(ipToString(ip)), argStr(port),
                    argStr(onDemand ? QStringLiteral(" (rendezvous)") : QString())));
}

void Kademlia::updateSessionVerdict()
{
    if (!m_prefs || !isConnected())
        return;
    // Open: TCP confirmed by 2 nodes, or UDP open and verified. Firewalled: the TCP
    // check finished without that. A later open result overrides.
    if (!isFirewalled() || UDPFirewallTester::isOpenAndVerified())
        m_sessionVerdict = BuddyStore::SessionVerdict::Open;
    else if (isFirewalledVerified())
        m_sessionVerdict = BuddyStore::SessionVerdict::Firewalled;
}

void Kademlia::notifyFirewallStateChange()
{
    // TCP/UDP verdicts change deep inside the testers with no signal of their own.
    // Compare once per tick so the GUI hears of it now, not at the 60 s stats push.
    const bool connected = isConnected();
    const bool tcpFW = isFirewalled();
    const bool udpFW = connected && UDPFirewallTester::isFirewalledUDP(true);
    const bool udpVerified = connected && UDPFirewallTester::isVerified();
    const uint8 state = static_cast<uint8>((tcpFW ? 1 : 0) | (udpFW ? 2 : 0)
                                           | (udpVerified ? 4 : 0) | (isFirewalledVerified() ? 8 : 0)
                                           | (isBuddyMissing() ? 16 : 0));
    if (state == m_lastFirewallState)
        return;
    const bool first = m_lastFirewallState == kFirewallStateUnknown;
    const bool tcpOpened = !first && (m_lastFirewallState & 1) && !tcpFW;
    m_lastFirewallState = state;
    if (!first)
        emit firewallStatusChanged(tcpFW);
    if (tcpOpened)
        emit tcpPortOpened();
}

} // namespace eMule::kad
