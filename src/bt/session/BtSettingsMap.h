#pragma once

/// @file BtSettingsMap.h
/// @brief BtSettings → libtorrent settings_pack, in one place (research doc §5.3, §7.5).
/// Internal to src/bt.

#include "BtTypes.h"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/settings_pack.hpp>

#include <string>

namespace eMule::bt {

class BtSettingsMap {
public:
    /// Everything the session takes from the settings. UPnP and NAT-PMP stay off: the
    /// app's PortMapper maps the port.
    static libtorrent::settings_pack toPack(const BtSettings& s);

    /// KB/s of the preferences → bytes/s of libtorrent; 0 = unlimited both ways.
    /// whether saved DHT nodes are too old to start from. @p seenSecs: when the session that
    /// saved them last had some; 0 = none saved
    static bool dhtNodesExpired(qint64 seenSecs, qint64 nowSecs, int maxAgeDays);
    static int rateBytes(quint32 kb);

    /// Whether libtorrent may be given DHT nodes by name: it asks the system DNS for them,
    /// proxy or not. No proxy: yes. SOCKS5: while dhtLookup. Others carry no UDP: never.
    static bool dhtNamesAllowed(const BtSettings& s);

    /// Drops the DHT nodes @p atp brings by name; those by address stay.
    static void dropDhtNames(libtorrent::add_torrent_params& atp);

    /// listen_interfaces: the bound addresses, else both wildcards; empty when blocked.
    static std::string listenInterfaces(const BtSettings& s);

    /// outgoing_interfaces: the bound addresses; empty = any.
    static std::string outgoingInterfaces(const BtSettings& s);

private:
    /// proxy_*: the Proxy page; none when no host or port.
    static void applyProxy(libtorrent::settings_pack& p, const BtSettings& s);
};

} // namespace eMule::bt
