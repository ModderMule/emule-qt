#include "session/BtPeerGate.h"

#include <libtorrent/aux_/peer_connection.hpp>
#include <libtorrent/aux_/socket_type.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/operations.hpp>
#include <libtorrent/peer_connection_handle.hpp>
#include <libtorrent/torrent_handle.hpp>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <unordered_map>
#include <variant>
#include <vector>

namespace eMule::bt {

namespace {

/// socket type only: get_peer_info() of an incoming peer inside new_connection()
/// derefs its not-yet-assigned torrent (download_queue_time) -> SIGSEGV
[[nodiscard]] bool isI2p(const lt::peer_connection_handle& pc)
{
    const auto conn = pc.native_handle();
    return conn && std::get_if<lt::i2p_stream>(&conn->get_socket()) != nullptr;
}

void close(lt::peer_connection_handle& pc)
{
    if (!pc.is_disconnecting())
        pc.disconnect(lt::errors::make_error_code(lt::errors::torrent_aborted), lt::operation_t::bittorrent);
}

/// a direct peer of a strict torrent: closed as soon as libtorrent lets us
class Refuse final : public lt::peer_plugin {
public:
    explicit Refuse(lt::peer_connection_handle pc) : m_pc(std::move(pc)) {}
    void on_connected() override { close(m_pc); }
    bool on_handshake(lt::span<char const>) override
    {
        close(m_pc);
        return true;
    }

private:
    lt::peer_connection_handle m_pc;
};

using StrictFlag = std::shared_ptr<std::atomic<bool>>;

class GateTorrent final : public lt::torrent_plugin {
public:
    explicit GateTorrent(StrictFlag strict) : m_strict(std::move(strict)) {}

    std::shared_ptr<lt::peer_plugin> new_connection(lt::peer_connection_handle const& pc) override
    {
        m_peers.push_back(pc);
        if (m_strict->load() && !isI2p(pc))
            return std::make_shared<Refuse>(pc);
        return {};
    }

    void tick() override
    {
        // network thread: drop closed connections, then the unwanted kind
        std::erase_if(m_peers, [](const lt::peer_connection_handle& pc) { return !pc.native_handle(); });
        auto which = static_cast<BtPeerGate::Drop>(m_drop.exchange(0));
        if (m_strict->load())
            which = BtPeerGate::Drop::Direct;
        if (which == BtPeerGate::Drop::None)
            return;
        for (lt::peer_connection_handle& pc : m_peers)
            if (!pc.is_disconnecting() && isI2p(pc) == (which == BtPeerGate::Drop::I2p))
                close(pc);
    }

    void request(BtPeerGate::Drop which) { m_drop.store(static_cast<int>(which)); }

private:
    std::vector<lt::peer_connection_handle> m_peers;   ///< network thread only
    std::atomic<int> m_drop{0};
    StrictFlag m_strict;
};

/// ut_pex's local message id (ut_pex.cpp extension_index)
constexpr int kUtPexMsg = 1;

/// ut_pex of one connection: while strict, no ut_pex handshake and no peer list taken.
/// An I2P peer of a mixed session may send clearnet endpoints we would dial
class StrictPexPeer final : public lt::peer_plugin {
public:
    StrictPexPeer(std::shared_ptr<lt::peer_plugin> inner, StrictFlag strict)
        : m_inner(std::move(inner)), m_strict(std::move(strict))
    {
    }
    lt::string_view type() const override { return m_inner->type(); }
    void add_handshake(lt::entry& e) override
    {
        if (!m_strict->load())
            m_inner->add_handshake(e);
    }
    bool on_extension_handshake(lt::bdecode_node const& h) override
    {
        return m_strict->load() || m_inner->on_extension_handshake(h);
    }
    bool on_extended(int length, int msg, lt::span<char const> body) override
    {
        if (m_strict->load())
            return msg == kUtPexMsg;
        return m_inner->on_extended(length, msg, body);
    }
    void tick() override
    {
        if (!m_strict->load())
            m_inner->tick();
    }

private:
    std::shared_ptr<lt::peer_plugin> m_inner;
    StrictFlag m_strict;
};

/// libtorrent's ut_pex for one torrent, held off its connections while strict
class StrictPexTorrent final : public lt::torrent_plugin {
public:
    StrictPexTorrent(std::shared_ptr<lt::torrent_plugin> inner, StrictFlag strict)
        : m_inner(std::move(inner)), m_strict(std::move(strict))
    {
    }
    std::shared_ptr<lt::peer_plugin> new_connection(lt::peer_connection_handle const& pc) override
    {
        auto p = m_inner->new_connection(pc);
        if (!p)
            return {};
        return std::make_shared<StrictPexPeer>(std::move(p), m_strict);
    }
    void tick() override { m_inner->tick(); }

private:
    std::shared_ptr<lt::torrent_plugin> m_inner;
    StrictFlag m_strict;
};

/// one torrent: a v1 or v2 hash in common (a magnet's v1 before a hybrid's metadata)
[[nodiscard]] bool same(const lt::info_hash_t& a, const lt::info_hash_t& b)
{
    return (a.has_v1() && b.has_v1() && a.v1 == b.v1) || (a.has_v2() && b.has_v2() && a.v2 == b.v2);
}

} // namespace

struct BtPeerGate::State {
    std::mutex mutex;
    std::map<lt::info_hash_t, std::weak_ptr<GateTorrent>> torrents;
    std::vector<lt::info_hash_t> strict;
    /// one flag per torrent, shared by its gate and its ut_pex; by each hash it has
    /// (was: one list scanned per torrent added: T^2 at start)
    using WeakFlag = std::weak_ptr<std::atomic<bool>>;
    std::unordered_map<lt::sha1_hash, WeakFlag> flagsV1;
    std::unordered_map<lt::sha256_hash, WeakFlag> flagsV2;
    std::size_t pruneFlagsAt = 64;
    std::size_t pruneTorrentsAt = 64;

    [[nodiscard]] bool isStrict(const lt::info_hash_t& h) const
    {
        return std::ranges::any_of(strict, [&h](const lt::info_hash_t& s) { return same(s, h); });
    }
    /// under mutex
    [[nodiscard]] StrictFlag flagOf(const lt::info_hash_t& h)
    {
        if (flagsV1.size() + flagsV2.size() >= pruneFlagsAt) {
            const auto gone = [](const auto& e) { return e.second.expired(); };
            std::erase_if(flagsV1, gone);
            std::erase_if(flagsV2, gone);
            pruneFlagsAt = 2 * (flagsV1.size() + flagsV2.size()) + 64;
        }
        StrictFlag f = knownFlag(h);
        if (!f)
            f = std::make_shared<std::atomic<bool>>(isStrict(h));
        if (h.has_v1())
            flagsV1[h.v1] = f;
        if (h.has_v2())
            flagsV2[h.v2] = f;
        return f;
    }
    /// under mutex; null: none
    [[nodiscard]] StrictFlag knownFlag(const lt::info_hash_t& h) const
    {
        if (h.has_v1())
            if (const auto it = flagsV1.find(h.v1); it != flagsV1.end())
                if (auto f = it->second.lock())
                    return f;
        if (h.has_v2())
            if (const auto it = flagsV2.find(h.v2); it != flagsV2.end())
                return it->second.lock();
        return {};
    }
};

namespace {

class GatePlugin final : public lt::plugin {
public:
    explicit GatePlugin(std::shared_ptr<BtPeerGate::State> s) : m_state(std::move(s)) {}

    std::shared_ptr<lt::torrent_plugin> new_torrent(lt::torrent_handle const& h, lt::client_data_t) override
    {
        std::scoped_lock lock(m_state->mutex);
        auto t = std::make_shared<GateTorrent>(m_state->flagOf(h.info_hashes()));
        if (m_state->torrents.size() >= m_state->pruneTorrentsAt) {
            std::erase_if(m_state->torrents, [](const auto& e) { return e.second.expired(); });
            m_state->pruneTorrentsAt = 2 * m_state->torrents.size() + 64;
        }
        m_state->torrents[h.info_hashes()] = t;
        return t;
    }

private:
    std::shared_ptr<BtPeerGate::State> m_state;
};

class PexPlugin final : public lt::plugin {
public:
    PexPlugin(std::shared_ptr<BtPeerGate::State> s, BtPeerGate::MakePex make) : m_state(std::move(s)), m_make(make) {}

    std::shared_ptr<lt::torrent_plugin> new_torrent(lt::torrent_handle const& h, lt::client_data_t data) override
    {
        auto inner = m_make(h, data);
        if (!inner)
            return {};
        std::scoped_lock lock(m_state->mutex);
        return std::make_shared<StrictPexTorrent>(std::move(inner), m_state->flagOf(h.info_hashes()));
    }

private:
    std::shared_ptr<BtPeerGate::State> m_state;
    BtPeerGate::MakePex m_make;
};

} // namespace

BtPeerGate::BtPeerGate()
    : m_state(std::make_shared<State>())
{
}

std::shared_ptr<lt::plugin> BtPeerGate::plugin() const
{
    return std::make_shared<GatePlugin>(m_state);
}

std::shared_ptr<lt::plugin> BtPeerGate::pexPlugin(MakePex make) const
{
    return std::make_shared<PexPlugin>(m_state, make);
}

void BtPeerGate::drop(const lt::info_hash_t& hashes, Drop which) const
{
    std::scoped_lock lock(m_state->mutex);
    for (const auto& [h, weak] : m_state->torrents)
        if (same(h, hashes))
            if (const auto t = weak.lock())
                static_cast<GateTorrent*>(t.get())->request(which);
}

void BtPeerGate::setStrict(const lt::info_hash_t& hashes, bool on) const
{
    std::scoped_lock lock(m_state->mutex);
    std::erase_if(m_state->strict, [&hashes](const lt::info_hash_t& s) { return same(s, hashes); });
    if (on)
        m_state->strict.push_back(hashes);
    if (hashes.has_v1())
        if (const auto it = m_state->flagsV1.find(hashes.v1); it != m_state->flagsV1.end())
            if (const auto f = it->second.lock())
                f->store(on);
    if (hashes.has_v2())
        if (const auto it = m_state->flagsV2.find(hashes.v2); it != m_state->flagsV2.end())
            if (const auto f = it->second.lock())
                f->store(on);
}

} // namespace eMule::bt
