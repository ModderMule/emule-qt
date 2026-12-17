#pragma once

/// @file BtPeerGate.h
/// @brief Drops a torrent's I2P or direct peers after its I2P mode changed.
///
/// libtorrent's set_flags(i2p_torrent) only gates new peers; the connected ones stay.
/// A session plugin keeps each torrent's connections and disconnects the unwanted kind
/// at its next tick, on libtorrent's network thread.
///
/// A strict torrent (I2P only while the session mixes) refuses direct peers for good:
/// at their handshake, and any left at each tick. Its ut_pex is held off (an I2P peer
/// of a mixed session may list clearnet peers); i2p_pex keeps working.

#include <libtorrent/extensions.hpp>
#include <libtorrent/info_hash.hpp>
#include <libtorrent/peer_connection_handle.hpp>

#include <memory>

namespace eMule::bt {

/// Network thread, also inside new_connection().
[[nodiscard]] bool isI2pPeer(const lt::peer_connection_handle& pc);

class BtPeerGate {
public:
    enum class Drop : int { None = 0, I2p = 1, Direct = 2 };

    BtPeerGate();

    using MakePex = std::shared_ptr<lt::torrent_plugin> (*)(lt::torrent_handle const&, lt::client_data_t);

    /// The plugin for session_params::extensions; once per session.
    [[nodiscard]] std::shared_ptr<lt::plugin> plugin() const;
    /// libtorrent's ut_pex (@p make) as a session plugin, off for strict torrents.
    [[nodiscard]] std::shared_ptr<lt::plugin> pexPlugin(MakePex make) const;
    /// Any thread: the torrent drops its @p which peers at the next tick.
    void drop(const lt::info_hash_t& hashes, Drop which) const;
    /// Any thread: the torrent refuses direct peers (@p on) or takes them again. Also
    /// before libtorrent has the torrent: applied when it comes.
    void setStrict(const lt::info_hash_t& hashes, bool on) const;

    struct State;

private:
    std::shared_ptr<State> m_state;
};

} // namespace eMule::bt
