#pragma once

/// @file BtLeechRules.h
/// @brief What makes a torrent peer a leecher: pure rules, no libtorrent type.
///
/// BtAddressSet: the IP list. leecherClient(): peer ID and client name. BtProgressLedger:
/// bytes sent to an address against the progress its peers report (per torrent).
/// BtUploadGuard feeds them and holds the uploads back. docs/bt-anti-leech.local.md

#include "BtTypes.h"

#include <QByteArrayView>
#include <QStringView>

#include <array>
#include <map>
#include <optional>
#include <vector>

namespace eMule::bt {

/// 16 bytes, network order; IPv4 as ::ffff:a.b.c.d
using BtPeerAddress = std::array<quint8, 16>;

class BtAddressSet {
public:
    BtAddressSet() = default;
    BtAddressSet(const std::vector<BtIpRange4>& v4, const std::vector<BtIpRange6>& v6);

    [[nodiscard]] bool contains(const BtPeerAddress& a) const;
    [[nodiscard]] bool isEmpty() const { return m_ranges.empty(); }

private:
    std::vector<BtIpRange6> m_ranges;   ///< sorted, disjoint
};

[[nodiscard]] BtPeerAddress mappedV4(quint32 hostOrder);
/// Whose uploads count together: an IPv4 address, an IPv6 /56.
[[nodiscard]] BtPeerAddress peerNet(BtPeerAddress a);
/// Loopback, link-local, private and unique local addresses.
[[nodiscard]] bool isLocalPeer(const BtPeerAddress& a);

/// A client known to leech (offline downloaders, traffic burners): the rule that hit, else
/// empty. @p peerId: 20 bytes; @p client: the extension handshake's "v", may be empty.
/// @p seeding: newer Xunlei versions upload while they download, so they only lose a seed.
[[nodiscard]] QString leecherClient(QByteArrayView peerId, QStringView client, bool seeding);

/// Bytes sent to each address of one torrent against what its peers say they have.
/// Counts survive reconnects. Several peers of an address (NAT): their progress adds up.
class BtProgressLedger {
public:
    enum class Cheat : quint8 {
        Gap,      ///< took much more than it reports to have
        Rewind,   ///< its progress starts over again and again
        Excess,   ///< took the torrent more than 1.5 times
    };
    struct Finding {
        Cheat kind = Cheat::Gap;
        qint64 sent = 0;
        qint64 reported = 0;
    };

    BtProgressLedger(qint64 totalSize, qint64 pieceLength, BtLeechLimits limits);

    /// @p sent: payload since the last call. @p have: bytes of the pieces it reports,
    /// nullopt = no bitfield yet. A finding drops the address' record.
    std::optional<Finding> update(const BtPeerAddress& net, quint64 conn, qint64 sent,
                                  std::optional<qint64> have, qint64 nowMs);
    void closed(const BtPeerAddress& net, quint64 conn, qint64 nowMs);

    [[nodiscard]] std::size_t size() const { return m_records.size(); }

private:
    struct Live {
        quint64 conn = 0;
        std::optional<qint64> have;
        qint64 belowSince = -1;   ///< reports less than the one before it at this address
        qint64 sent = 0;          ///< what it took on this connection
    };
    struct Record {
        qint64 sent = 0;
        qint64 retired = 0;    ///< progress of peers that are gone and were not the ones here now
        qint64 departed = 0;   ///< progress of the last peer that left
        qint64 suspectSince = -1;
        qint64 lastSeen = 0;
        int rewinds = 0;
        std::size_t peak = 0;   ///< most peers at once
        std::vector<Live> live;
    };
    void setHave(Record& r, Live& live, qint64 have, qint64 nowMs) const;
    [[nodiscard]] std::optional<Finding> judge(Record& r, qint64 nowMs) const;
    void prune(qint64 nowMs);

    qint64 m_total;
    qint64 m_piece;
    BtLeechLimits m_limits;
    std::map<BtPeerAddress, Record> m_records;
};

} // namespace eMule::bt
