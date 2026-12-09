#include "pch.h"
/// @file KadPrefs.cpp
/// @brief Kademlia runtime preferences implementation.

#include "kademlia/KadPrefs.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadDefines.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadRoutingZone.h"
#include "app/AppContext.h"
#include "net/natt/NatRendezvous.h"
#include "client/ClientList.h"
#include "crypto/MD5Hash.h"
#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/OtherFunctions.h"

#include <QFile>
#include <QByteArray>


namespace eMule::kad {

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

KadPrefs::KadPrefs(const QString& configDir)
{
    m_filename = configDir + QStringLiteral("/preferencesKad.dat");

    // Generate random KadID
    m_clientId.setValueRandom();

    // Init client hash from global preferences user hash
    auto userHash = thePrefs.userHash();
    m_clientHash.setValueBE(userHash.data());

    m_lastContact = 0;

    readFile();
}

KadPrefs::~KadPrefs()
{
    writeFile();
}

// ---------------------------------------------------------------------------
// Public methods — Identity
// ---------------------------------------------------------------------------

UInt128 KadPrefs::kadId() const
{
    return m_clientId;
}

void KadPrefs::setKadId(const UInt128& id)
{
    m_clientId = id;
}

UInt128 KadPrefs::clientHash() const
{
    return m_clientHash;
}

void KadPrefs::setClientHash(const UInt128& hash)
{
    m_clientHash = hash;
}

// ---------------------------------------------------------------------------
// Public methods — Network
// ---------------------------------------------------------------------------

uint32 KadPrefs::ipAddress() const
{
    return m_ip;
}

void KadPrefs::setIPAddress(uint32 ip)
{
    const uint32 previous = m_ip;
    const bool wasConfirmed = m_ipConfirmed;
    m_ip = ip;
    m_ipConfirmed = ip != 0;
    m_ipLast = 0;
    m_ipLastFrom = 0;

    // Kad outranks the ED2K-derived address in AppContext::publicIP(), so a new
    // value here changes our effective public IP and invalidates every server
    // UDP key — and nothing calls AppContext::setPublicIP() to notice.
    if (m_ip != 0 && (m_ip != previous || !wasConfirmed))
        theApp.onEffectivePublicIPChanged(m_ip);
    if (m_ip != previous && m_ip != 0) {
        // a real change, not the first address: NAT mappings and peers' view of us moved
        if (previous != 0)
            if (auto* kad = Kademlia::instance())
                kad->onAddressChanged();
    }
}

bool KadPrefs::reportIPAddress(uint32 ip, uint32 reporter)
{
    if (!isGoodIP(htonl(ip)))
        return false;
    if (ip == m_ip) {
        // still the same: a lone other claim before this was wrong
        m_ipLast = 0;
        m_ipLastFrom = 0;
        // a node of this session agrees with the saved address: usable as our key IP now
        if (!m_ipConfirmed) {
            m_ipConfirmed = true;
            theApp.onEffectivePublicIPChanged(m_ip);
        }
    } else if (ip != m_ipLast) {
        m_ipLast = ip;
        m_ipLastFrom = reporter;
    } else if (reporter != m_ipLastFrom) {
        setIPAddress(ip);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Public methods — Recheck IP
// ---------------------------------------------------------------------------

bool KadPrefs::recheckIP() const
{
    return m_recheckIp < KADEMLIAFIREWALLCHECKS;
}

void KadPrefs::setRecheckIP()
{
    m_recheckIp = 0;
    setFirewalled(); // snapshots m_lastFirewallState and resets m_firewallCounter
}

void KadPrefs::incRecheckIP(time_t now)
{
    // MFC just increments the counter (Prefs.cpp:290-293). The port previously
    // also called setFindBuddy(true) here on a firewalled result, firing a buddy
    // search immediately on a possibly-false firewalled status; buddy acquisition
    // now goes through the normal timer instead.
    ++m_recheckIp;
    if (m_recheckIp == KADEMLIAFIREWALLCHECKS)
        m_recheckDoneAt = now;
}

bool KadPrefs::recheckSettled(time_t graceSecs, time_t now) const
{
    return !recheckIP() && now - m_recheckDoneAt >= graceSecs;
}

// ---------------------------------------------------------------------------
// Public methods — Connection
// ---------------------------------------------------------------------------

bool KadPrefs::hasHadContact() const
{
    if (m_lastContact != 0)
        return (time(nullptr) - m_lastContact) < KADEMLIADISCONNECTDELAY;
    return false;
}

void KadPrefs::setLastContact(time_t when)
{
    m_lastContact = when;
}

time_t KadPrefs::lastContact() const
{
    return m_lastContact;
}

// ---------------------------------------------------------------------------
// Public methods — Firewall
// ---------------------------------------------------------------------------

bool KadPrefs::firewalled() const
{
    if (m_firewallCounter < 2) {
        // Not enough peers confirmed we are reachable.
        // If still rechecking, use last known state to avoid false lowID.
        // If done rechecking with < 2 confirmations, we are firewalled.
        // Matches MFC: return !GetRecheckIP() || m_bLastFirewallState;
        return !recheckIP() || m_lastFirewallState;
    }
    return false;
}

void KadPrefs::setFirewalled()
{
    // Snapshot the raw result of the cycle that just ended, reset the counter
    // (MFC CPrefs::SetFirewalled)
    m_lastFirewallState = (m_firewallCounter < 2);
    m_firewallCounter = 0;
}

void KadPrefs::incFirewalled()
{
    ++m_firewallCounter;
}

// ---------------------------------------------------------------------------
// Public methods — Storage limits
// ---------------------------------------------------------------------------

uint8 KadPrefs::totalFile() const { return m_totalFile; }
void KadPrefs::setTotalFile(uint8 val) { m_totalFile = val; }

uint8 KadPrefs::totalStoreSrc() const { return m_totalStoreSrc; }
void KadPrefs::setTotalStoreSrc(uint8 val) { m_totalStoreSrc = val; }

uint8 KadPrefs::totalStoreKey() const { return m_totalStoreKey; }
void KadPrefs::setTotalStoreKey(uint8 val) { m_totalStoreKey = val; }

uint8 KadPrefs::totalSource() const { return m_totalSource; }
void KadPrefs::setTotalSource(uint8 val) { m_totalSource = val; }

uint8 KadPrefs::totalNotes() const { return m_totalNotes; }
void KadPrefs::setTotalNotes(uint8 val) { m_totalNotes = val; }

uint8 KadPrefs::totalStoreNotes() const { return m_totalStoreNotes; }
void KadPrefs::setTotalStoreNotes(uint8 val) { m_totalStoreNotes = val; }

// ---------------------------------------------------------------------------
// Public methods — Stats
// ---------------------------------------------------------------------------

uint32 KadPrefs::kademliaUsers() const
{
    return m_kademliaUsers;
}

void KadPrefs::setKademliaUsers(uint32 val)
{
    m_kademliaUsers = val;
}

uint32 KadPrefs::kademliaFiles() const
{
    return m_kademliaFiles;
}

void KadPrefs::setKademliaFiles(uint32 averageFileCount)
{
    m_kademliaFiles = std::max(averageFileCount, uint32{108}) * m_kademliaUsers;
}

// ---------------------------------------------------------------------------
// Public methods — Publish / buddy
// ---------------------------------------------------------------------------

bool KadPrefs::publish() const
{
    return m_publish;
}

void KadPrefs::setPublish(bool val)
{
    m_publish = val;
}

bool KadPrefs::findBuddy()
{
    if (m_findBuddy) {
        m_findBuddy = false;
        return true;
    }
    return false;
}

void KadPrefs::setFindBuddy(bool val)
{
    m_findBuddy = val;
}

// ---------------------------------------------------------------------------
// Public methods — External port
// ---------------------------------------------------------------------------

bool KadPrefs::useExternKadPort() const
{
    if (Kademlia::instance() && Kademlia::instance()->isRunningInLANMode())
        return false;
    // MFC Prefs.cpp:404 — no "port known" check here. Gating on it sent
    // TAG_SOURCEUPORT=intern port until the port was learned; v6+ nodes then
    // answered HELLO_REQ on that port and a port-rewriting NAT dropped it (#64).
    // Callers wanting the port value check externalKadPort() != 0 themselves.
    return m_useExternKadPort;
}

void KadPrefs::setUseExternKadPort(bool val)
{
    m_useExternKadPort = val;
}

uint16 KadPrefs::externalKadPort() const
{
    return m_externKadPort;
}

void KadPrefs::setExternKadPort(uint16 port, uint32 fromIP)
{
    // MFC Prefs.cpp:420-445: two of up to three askers must agree.
    if (!findExternKadPort(false))
        return;
    if (std::ranges::find(m_externPortIPs, fromIP) != m_externPortIPs.end())
        return;   // one answer per IP

    m_externPortIPs.push_back(fromIP);
    if (std::ranges::find(m_externPorts, port) != m_externPorts.end()) {
        m_externKadPort = port;
        // pad: the check is finished even though fewer IPs were asked
        m_externPortIPs.resize(kExternalPortAskIPs, 0);
        return;
    }
    m_externPorts.push_back(port);
    if (!findExternKadPort(false)) {
        logKad(QStringLiteral("Kad: external port seems unreliable, not using it for firewall checks"));
        m_externKadPort = 0;
    }
}

bool KadPrefs::findExternKadPort(bool reset)
{
    if (reset) {
        m_externPortIPs.clear();
        m_externPorts.clear();
    }
    // No point discovering an external port in LAN mode. MFC Prefs.cpp:455.
    if (Kademlia::instance() && Kademlia::instance()->isRunningInLANMode())
        return false;
    return m_externPortIPs.size() < kExternalPortAskIPs;
}

uint16 KadPrefs::internKadPort() const
{
    return theApp.listeningUdpPort();
}

// ---------------------------------------------------------------------------
// Public methods — Connect options
// ---------------------------------------------------------------------------

uint8 KadPrefs::myConnectOptions(bool encryption, bool callback) const
{
    // Connect options byte — MFC: OtherFunctions.cpp GetMyConnectOptions()
    // Bit 0: CryptLayer Supported
    // Bit 1: CryptLayer Requested
    // Bit 2: CryptLayer Required
    // Bit 3: Direct UDP Callback
    // Bits 4-7: Reserved
    uint8 options = 0;
    if (encryption) {
        if (thePrefs.cryptLayerSupported())
            options |= 0x01;
        if (thePrefs.cryptLayerRequested())
            options |= 0x02;
        if (thePrefs.cryptLayerRequired())
            options |= 0x04;
    }
    // Direct callback: only when ed2k-firewalled (low ID from server),
    // Kad running, UDP verified open — allows bypassing TCP via UDP relay.
    auto* kadInst = Kademlia::instance();
    if (callback && theApp.isFirewalled()
        && kadInst && kadInst->isRunning()
        && UDPFirewallTester::isOpenAndVerified()) {
        options |= 0x08;
    }
    // A LowID reachable through a NAT rendezvous + QUIC, as the compatibility target does
    if (callback && natt::NatRendezvous::quicAvailable())
        options |= CONNECT_OPT_NATT_QUIC;
    return options;
}

// ---------------------------------------------------------------------------
// Public methods — Firewall stats
// ---------------------------------------------------------------------------

void KadPrefs::statsIncUDPFirewalledNodes(bool fw)
{
    if (fw)
        ++m_statsUDPFirewalledNodes;
    else
        ++m_statsUDPOpenNodes;
}

void KadPrefs::statsIncTCPFirewalledNodes(bool fw)
{
    if (fw)
        ++m_statsTCPFirewalledNodes;
    else
        ++m_statsTCPOpenNodes;
}

float KadPrefs::statsGetFirewalledRatio(bool udp) const
{
    // Requires a minimum sample of open nodes (>10), otherwise the ratio is just
    // noise. The old code returned a ratio from any non-zero total. MFC Prefs.cpp:466-478.
    uint32 open = udp ? m_statsUDPOpenNodes : m_statsTCPOpenNodes;
    uint32 fw = udp ? m_statsUDPFirewalledNodes : m_statsTCPFirewalledNodes;
    if (fw > 0 && open > 10)
        return static_cast<float>(fw) / static_cast<float>(fw + open);
    return 0.0f;
}

float KadPrefs::statsFirewalledModifyTotal()
{
    // Blends the old fixed 20% firewalled assumption with the measured firewalled
    // ratio, weighted by how many v8+ contacts we have. Shared by both user-count
    // estimators. MFC RoutingZone.cpp:778-793 / Kademlia.cpp:589-608.
    constexpr float kOld = 1.20f;
    float neu;
    if (UDPFirewallTester::isFirewalledUDP(true))
        neu = 1.40f;                                 // firewalled: assume 40% firewalled v8+
    else if (statsGetFirewalledRatio(true) > 0.0f)
        neu = 1.0f + statsGetFirewalledRatio(true);
    else
        neu = 0.0f;
    const float newRatio = statsGetKadV8Ratio();
    if (newRatio > 0.0f && neu > 0.0f)
        return (newRatio * neu) + ((1.0f - newRatio) * kOld);
    return kOld;
}

float KadPrefs::statsGetKadV8Ratio()
{
    // Cache result for 60 seconds
    if (m_statsKadV8LastChecked != 0 && (time(nullptr) - m_statsKadV8LastChecked) < 60)
        return m_kadV8Ratio;

    m_statsKadV8LastChecked = time(nullptr);

    if (m_routingZone) {
        uint32 v8Contacts = 0;
        uint32 nonV8Contacts = 0;
        m_routingZone->getNumContacts(v8Contacts, nonV8Contacts, KADEMLIA_VERSION8_49b);
        uint32 total = v8Contacts + nonV8Contacts;
        if (total > 0)
            m_kadV8Ratio = static_cast<float>(v8Contacts) / static_cast<float>(total);
        else
            m_kadV8Ratio = 0.0f;
    }

    return m_kadV8Ratio;
}

// ---------------------------------------------------------------------------
// Public methods — UDP verify key
// ---------------------------------------------------------------------------

uint32 KadPrefs::getUDPVerifyKey(uint32 targetIP)
{
    uint64 buffer = (static_cast<uint64>(thePrefs.kadUDPKey()) << 32) | targetIP;
    eMule::MD5Hasher md5(reinterpret_cast<const uint8*>(&buffer), sizeof(buffer));
    const uint8* rawHash = md5.getRawHash();

    // XOR-fold 4 chunks of 4 bytes → single uint32
    uint32 result = 0;
    for (int i = 0; i < 4; ++i) {
        uint32 chunk;
        std::memcpy(&chunk, rawHash + i * 4, 4);
        result ^= chunk;
    }
    // Ensure non-zero: result = (result % 0xFFFFFFFE) + 1
    return (result % 0xFFFFFFFEu) + 1;
}

// ---------------------------------------------------------------------------
// Public methods — RoutingZone link
// ---------------------------------------------------------------------------

void KadPrefs::setRoutingZone(RoutingZone* zone)
{
    m_routingZone = zone;
}

// ---------------------------------------------------------------------------
// Private methods
// ---------------------------------------------------------------------------

void KadPrefs::readFile()
{
    if (BackgroundFileWriter::instance().pending(m_filename))
        BackgroundFileWriter::instance().flush();   // Kad restarted before the last write landed
    QFile file(m_filename);
    if (!file.exists())
        return;

    if (!file.open(QIODevice::ReadOnly)) {
        logKad(QStringLiteral("Failed to open Kad preferences file: %1").arg(m_filename));
        return;
    }

    QDataStream in(&file);
    in.setByteOrder(QDataStream::LittleEndian);

    // Binary format: uint32 IP | uint16 reserved | 16-byte KadID | uint8 tagCount(0)
    if (file.size() < 23) {
        logKad(QStringLiteral("Kad preferences file too small: %1").arg(m_filename));
        return;
    }

    uint32 ip = 0;
    uint16 reserved = 0;
    in >> ip >> reserved;

    // MFC uses ReadUInt128 → GetDataPtr() (raw host-order bytes).
    // Note this zeroes m_clientId before reading, discarding the random ID the
    // constructor generated — so *every* path out of here must leave a valid ID
    // behind, or we would run with KadID 0 and be trivially locatable.
    m_clientId = UInt128();
    if (in.readRawData(reinterpret_cast<char*>(m_clientId.getDataPtr()), 16) != 16) {
        logKad(QStringLiteral("Failed to read KadID from: %1 — generating a new one").arg(m_filename));
        m_clientId.setValueRandom();
        return;
    }

    // Get rid of invalid Kad IDs which older versions may have stored, and of a
    // corrupted (all-zero) file. MFC Prefs.cpp:108-110.
    if (m_clientId == 0u) {
        logKad(QStringLiteral("Kad: stored KadID was all-zero — generating a new one"));
        m_clientId.setValueRandom();
    }

    uint8 tagCount = 0;
    in >> tagCount;

    m_ip = ip;
}

void KadPrefs::writeFile()
{
    QByteArray data;
    QDataStream out(&data, QIODevice::WriteOnly);
    out.setByteOrder(QDataStream::LittleEndian);

    out << m_ip << uint16{0};

    // MFC uses WriteUInt128 → GetData() (raw host-order bytes).
    out.writeRawData(reinterpret_cast<const char*>(m_clientId.getData()), 16);

    out << uint8{0}; // tag count

    if (out.status() != QDataStream::Ok) {
        logKad(QStringLiteral("Failed to encode Kad preferences file: %1").arg(m_filename));
        return;
    }
    // fsync off the main thread (#169); the writer logs a failed write
    BackgroundFileWriter::instance().write(m_filename, std::move(data), {});
}

} // namespace eMule::kad
