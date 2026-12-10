#pragma once

/// @file KadRoutingZone.h
/// @brief Kademlia routing table tree (ported from kademlia/routing/RoutingZone.h).
///
/// The routing table is a binary tree of zones; each leaf holds a RoutingBin
/// (K-bucket).  The tree splits when a bin overflows and the zone is close
/// enough to the local node ID.

#include "kademlia/KadTypes.h"
#include "kademlia/KadUDPKey.h"
#include "kademlia/KadUInt128.h"
#include "utils/Types.h"

#include <QObject>
#include <QString>

#include <cstdint>
#include <ctime>
#include <vector>

namespace eMule { class SafeFile; }

namespace eMule::kad {

class Contact;
class RoutingBin;

/// A single zone in the Kademlia routing tree.
class RoutingZone : public QObject {
    Q_OBJECT

public:
    /// Construct the root zone.
    RoutingZone(const UInt128& localKadId, const QString& nodesFilePath,
                QObject* parent = nullptr);

    ~RoutingZone() override;

    RoutingZone(const RoutingZone&) = delete;
    RoutingZone& operator=(const RoutingZone&) = delete;

    // -- Contact management ---------------------------------------------------

    /// Validate IP and add a contact (main entry point). @p outIPVerified (MFC
    /// bIPVerified by ref) gets the stored flag after an add or update.
    bool add(const UInt128& id, uint32 ip, uint16 udpPort, uint16 tcpPort,
             uint8 version, const KadUDPKey& udpKey, bool ipVerified,
             bool update, bool fromHello, bool fromNodesDat,
             bool* outIPVerified = nullptr);

    /// Add without IP validation (already checked). Returns true if the contact was
    /// added or an existing entry updated, false if the table was not touched.
    bool addUnfiltered(const UInt128& id, uint32 ip, uint16 udpPort, uint16 tcpPort,
                       uint8 version, const KadUDPKey& udpKey, bool ipVerified,
                       bool update, bool fromHello, bool fromNodesDat,
                       bool* outIPVerified = nullptr);

    /// Tree-walk add of a pre-built contact. True only for a new entry; `update`
    /// is cleared unless an existing entry was updated.
    bool add(Contact* contact, bool& update, bool& ipVerified);

    // -- Queries --------------------------------------------------------------

    [[nodiscard]] Contact* getContact(const UInt128& id) const;
    [[nodiscard]] Contact* getContact(uint32 ip, uint16 port, bool tcpPort) const;

    [[nodiscard]] Contact* getRandomContact(uint32 maxType, uint32 minVersion) const;

    [[nodiscard]] uint32 getNumContacts() const;
    void getNumContacts(uint32& inOutContacts, uint32& inOutFilteredContacts,
                        uint8 minVersion) const;

    /// Vet a contact received in a KADEMLIA2_RES routing answer.
    /// Similar to the checks add() applies, except duplicates are allowed.
    /// Non-static: it consults the routing table for KadID hijack attempts.
    /// MFC RoutingZone.cpp:928-948.
    [[nodiscard]] bool isAcceptableContact(const Contact* contact) const;

    // -- Bulk operations ------------------------------------------------------

    void getAllEntries(ContactArray& result, bool emptyFirst = true) const;

    void getClosestTo(uint32 maxType, const UInt128& target,
                      const UInt128& distance, uint32 maxRequired,
                      ContactMap& result, bool emptyFirst = true,
                      bool setInUse = false) const;

    void getBootstrapContacts(ContactArray& result, uint32 maxRequired) const;

    /// Convenience method: create a Contact from params and add/update it.
    /// @param update    allow an existing entry with this KadID to be modified.
    /// @param fromHello stamp the contact as having completed a HELLO handshake.
    /// Both default to true for the HELLO paths; the KADEMLIA2_RES routing-answer
    /// path must pass false for both (MFC RoutingZone.cpp:816), otherwise a
    /// search response can rewrite routing entries and forge handshake state.
    bool addOrUpdateContact(const UInt128& id, uint32 ip, uint16 udpPort, uint16 tcpPort,
                            uint8 version, const KadUDPKey& udpKey, bool ipVerified,
                            bool update = true, bool fromHello = true,
                            bool* outIPVerified = nullptr);

    // -- Maintenance ----------------------------------------------------------

    void consolidate();
    /// Process big timer for this leaf zone (non-recursive).
    /// Returns true if a randomLookup was triggered (zone qualifies).
    [[nodiscard]] bool onBigTimer();
    /// @p offline: own network down (KadNetworkWatch). Contacts are still
    /// HELLOed as probes but neither aged nor removed.
    void onSmallTimer(bool offline = false);
    /// Undo the aging of this leaf's contacts since @p since (went offline).
    void voidChecksSince(time_t since);
    /// Mark every contact of this leaf for a recheck at @p now (catch-up).
    void markRecheckAll(time_t now);

    [[nodiscard]] time_t nextBigTimer() const { return m_nextBigTimer; }
    void setNextBigTimer(time_t t) { m_nextBigTimer = t; }
    [[nodiscard]] time_t nextSmallTimer() const { return m_nextSmallTimer; }
    void setNextSmallTimer(time_t t) { m_nextSmallTimer = t; }

    [[nodiscard]] uint32 estimateCount() const;

    /// Leaf zones under this one (this one if a leaf).
    void getLeaves(std::vector<RoutingZone*>& out);
    /// Merge rejects still pinned by a search, freed once unpinned (root only).
    [[nodiscard]] std::size_t orphanCount() const { return m_orphans.size(); }

    /// Build the keyspace target this zone's refresh lookup should probe:
    /// (zoneIndex << (128 - level)) padded with random low bits, XORed with the
    /// local KadID.  Exposed separately from randomLookup() so it can be tested
    /// without a live SearchManager.
    [[nodiscard]] UInt128 randomLookupTarget() const;

    /// The pure computation behind randomLookupTarget(), independent of any
    /// zone instance so the prefix math can be checked at arbitrary levels.
    [[nodiscard]] static UInt128 makeRandomLookupTarget(const UInt128& zoneIndex,
                                                        uint32 level,
                                                        const UInt128& localKadId);

    bool verifyContact(const UInt128& id, uint32 ip);
    [[nodiscard]] bool hasOnlyLANNodes() const;

    // -- File I/O -------------------------------------------------------------

    void readFile(const QString& specialNodesdat = {});
    void writeFile();

    // -- Static access --------------------------------------------------------

    [[nodiscard]] static const UInt128& localKadId() { return s_localKadId; }
    [[nodiscard]] static const QString& nodesFilename() { return s_nodesFilename; }

signals:
    void contactAdded(Contact* contact);
    void contactUpdated(Contact* contact);
    void contactRemoved(Contact* contact);

private:
    /// Internal child zone constructor.
    RoutingZone(RoutingZone* superZone, uint32 level, const UInt128& zoneIndex);

    void init(RoutingZone* superZone, uint32 level, const UInt128& zoneIndex);

    [[nodiscard]] bool isLeaf() const;
    [[nodiscard]] bool canSplit() const;
    void split();
    [[nodiscard]] RoutingZone* genSubZone(int side);

    [[nodiscard]] uint32 topDepth() const;
    [[nodiscard]] uint32 getMaxDepth() const;
    [[nodiscard]] RoutingBin* randomBin() const;

    /// Contact that failed re-add on merge: delete, or park on the root's
    /// orphan list while a search still pins it (inUse).
    void dropMergedContact(Contact* c);
    void freeUnusedOrphans();

    void readBootstrapNodesDat(SafeFile& sf);
    void randomLookup();
    void setAllContactsVerified();

    RoutingZone* m_subZones[2] = {nullptr, nullptr};
    RoutingZone* m_superZone = nullptr;
    RoutingBin* m_bin = nullptr;
    UInt128 m_zoneIndex;
    uint32 m_level = 0;
    time_t m_nextSmallTimer = 0;
    time_t m_nextBigTimer = 0;
    std::vector<Contact*> m_orphans;   // root only: merge rejects still pinned by searches

    static UInt128 s_localKadId;
    static QString s_nodesFilename;
};

} // namespace eMule::kad
