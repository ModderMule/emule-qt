#pragma once

/// @file BtUploadGuard.h
/// @brief No upload to leechers; the connection and our download from them stay.
///
/// A peer plugin judges each peer by the IP list, its client and the progress it reports
/// (BtLeechRules). A hit is choked and its "interested" kept from libtorrent: it takes no
/// upload slot, and is let in again when the hit ends. Peers over I2P, web seeds, the local
/// network and (skipPrivate) private tracker torrents are left alone. Judged on libtorrent's
/// network thread.

#include "BtTypes.h"
#include "session/BtLeechRules.h"

#include <libtorrent/extensions.hpp>
#include <libtorrent/info_hash.hpp>

#include <functional>
#include <memory>

namespace eMule::bt {

/// Uploads to a peer were stopped.
struct BtUploadBan {
    enum class Reason : quint8 { None, IpList, Client, Behaviour };
    lt::info_hash_t hashes;
    QString peer;     ///< ip:port
    QString client;
    Reason reason = Reason::None;
    QString detail;   ///< English
};

class BtUploadGuard {
public:
    struct Config {
        bool behaviour = false;
        bool clients = false;
        bool skipPrivate = true;   ///< private tracker torrents (ALT): nothing is judged
        BtLeechLimits limits;
    };
    /// Called on libtorrent's network thread, at most once an hour per address and reason.
    using Notify = std::function<void(const BtUploadBan&)>;

    explicit BtUploadGuard(Notify notify);

    /// The plugin for session_params::extensions; once per session.
    [[nodiscard]] std::shared_ptr<lt::plugin> plugin() const;
    /// Any thread; connected peers follow within a second. Behaviour off forgets its bans.
    void configure(const Config& config) const;
    /// The IP list, empty = none. Any thread.
    void setList(BtAddressSet list) const;

    struct State;

private:
    std::shared_ptr<State> m_state;
};

} // namespace eMule::bt
