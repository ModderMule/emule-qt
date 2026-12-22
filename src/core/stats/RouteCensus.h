#pragma once

/// @file RouteCensus.h
/// @brief How many different clients we were connected to, by address family and transport.
///
/// eD2K clients count by user hash once their hello arrived, ed3k nodes by node ID once the
/// handshake is done; dialled and accepted connections alike. A client met on two routes
/// counts in both.
///
/// Counting and persistence are CountryCensus (routecensus.dat), a route in place of the
/// country. Owned by CoreSession. Daemon thread only.

#include "stats/CountryCensus.h"

#include <QCborMap>

namespace eMule {

class RouteCensus : public CountryCensus {
public:
    /// Values are stored in the file: never renumber.
    enum class Route : uint16 {
        Ed2kIPv4 = 1,
        Ed2kIPv6 = 2,
        Ed2kTcp  = 3,   ///< file data went either way over plain TCP
        Ed2kQuic = 4,   ///< … over a QUIC NAT-T stream
        Ed3kIPv4 = 5,
        Ed3kIPv6 = 6,
    };

    /// @p dir holds routecensus.dat and its backup; empty keeps it in memory only.
    explicit RouteCensus(const QString& dir = {});

    /// @p id is 16 bytes (user hash, node ID); a null one is not a client.
    void note(Route route, const uint8* id);

    [[nodiscard]] uint64 count(Route route, Scope scope) const;

    /// clientsIPv4, clientsIPv6, clientsTcp, clientsQuic
    [[nodiscard]] QCborMap ed2kToCbor(Scope scope) const;
    /// clientsIPv4, clientsIPv6
    [[nodiscard]] QCborMap ed3kToCbor(Scope scope) const;
};

} // namespace eMule
