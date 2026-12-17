#include "session/BtUploadGuard.h"
#include "session/BtPeerGate.h"

#include <libtorrent/aux_/peer_connection.hpp>
#include <libtorrent/aux_/torrent.hpp>
#include <libtorrent/bdecode.hpp>
#include <libtorrent/peer_connection_handle.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>

#include <QHostAddress>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

namespace eMule::bt {

namespace {

using Reason = BtUploadBan::Reason;

[[nodiscard]] qint64 nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

[[nodiscard]] BtPeerAddress addressOf(const lt::address& a)
{
    return a.is_v4() ? mappedV4(a.to_v4().to_uint()) : BtPeerAddress(a.to_v6().to_bytes());
}

[[nodiscard]] QString mib(qint64 bytes)
{
    return QString::number(double(bytes) / (1024 * 1024), 'f', 1) + QStringLiteral(" MiB");
}

[[nodiscard]] QString describe(const BtProgressLedger::Finding& f)
{
    switch (f.kind) {
    case BtProgressLedger::Cheat::Gap:
        return QStringLiteral("took %1 but reports %2").arg(mib(f.sent), mib(f.reported));
    case BtProgressLedger::Cheat::Rewind:
        return QStringLiteral("its progress keeps starting over, took %1").arg(mib(f.sent));
    case BtProgressLedger::Cheat::Excess:
        return QStringLiteral("took %1, more than the torrent holds").arg(mib(f.sent));
    }
    return {};
}

} // namespace

struct BtUploadGuard::State {
    struct AddressBan {
        qint64 until = 0;
        QString detail;
    };

    std::mutex mutex;
    Config config;
    std::shared_ptr<const BtAddressSet> list;
    std::map<BtPeerAddress, AddressBan> bans;                    ///< by behaviour, all torrents
    std::map<std::pair<BtPeerAddress, Reason>, qint64> told;     ///< last Notify
    /// moves with each change above: peers look again
    std::atomic<quint32> generation{1};
    Notify notify;
};

namespace {

/// What the peers of one torrent share. Network thread only.
struct GuardedTorrent {
    std::shared_ptr<BtUploadGuard::State> state;
    lt::torrent_handle handle;
    bool seeding = false;
    std::unique_ptr<BtProgressLedger> ledger;
    quint32 ledgerGeneration = 0;
    quint64 nextConn = 0;
    std::optional<bool> privacy;

    /// The private flag (ALT); nullopt: no metadata yet
    std::optional<bool> isPrivate()
    {
        if (!privacy) {
            if (const auto t = handle.native_handle(); t && t->valid_metadata())
                privacy = t->torrent_file().priv();
        }
        return privacy;
    }
    /// Not judged. Without metadata neither: nothing to upload yet, and maybe private.
    bool exempt(const BtUploadGuard::Config& config) { return config.skipPrivate && isPrivate().value_or(true); }

    /// nullptr: no metadata yet
    BtProgressLedger* progress(const BtLeechLimits& limits)
    {
        if (!ledger) {
            const auto t = handle.native_handle();
            if (!t || !t->valid_metadata())
                return nullptr;
            pieceLength = t->torrent_file().piece_length();
            ledger = std::make_unique<BtProgressLedger>(t->torrent_file().total_size(), pieceLength, limits);
        }
        return ledger.get();
    }
    qint64 pieceLength = 0;
};

class GuardPeer final : public lt::peer_plugin {
public:
    GuardPeer(std::shared_ptr<GuardedTorrent> torrent, lt::peer_connection_handle pc)
        : m_torrent(std::move(torrent))
        , m_pc(std::move(pc))
        , m_address(addressOf(m_pc.remote().address()))
        , m_net(peerNet(m_address))
        , m_conn(++m_torrent->nextConn)
    {
    }

    bool on_handshake(lt::span<char const>) override
    {
        if (m_gone || m_pc.is_disconnecting())
            return true;   // refused already (BtPeerGate)
        m_handshakeMs = nowMs();
        judge(m_handshakeMs);   // before it can ask for anything
        return true;
    }
    bool on_extension_handshake(lt::bdecode_node const& h) override
    {
        const auto v = h.dict_find_string_value("v");
        m_client = QString::fromUtf8(v.data(), static_cast<qsizetype>(v.size())).left(100);
        if (m_handshakeMs != 0 && !m_pc.is_disconnecting())
            judge(nowMs());   // it has a name now; a tick is long for a fast peer
        return true;
    }

    bool on_interested() override
    {
        m_wants = true;
        return m_reason != Reason::None;   // kept from libtorrent: no slot for it
    }
    bool on_not_interested() override
    {
        if (!m_cutting)
            m_wants = false;
        return false;
    }
    bool on_request(lt::peer_request const&) override
    {
        // unchoked ahead at the handshake: choked now, so libtorrent rejects it
        if (m_reason != Reason::None)
            m_pc.choke_this_peer();
        return false;
    }

    bool on_bitfield(lt::bitfield const&) override { return told(); }
    bool on_have_all() override { return told(); }
    bool on_have_none() override { return told(); }
    bool on_have(lt::piece_index_t) override { return told(); }

    void sent_payload(int bytes) override { m_sent += bytes; }

    void tick() override
    {
        if (m_handshakeMs == 0 || m_pc.is_disconnecting())
            return;
        const qint64 now = nowMs();
        if (m_generation != m_torrent->state->generation.load() || m_seeding != m_torrent->seeding
            || m_private != m_torrent->isPrivate() || (m_banUntil != 0 && now >= m_banUntil))
            judge(now);
        // letting it in again can drop it as redundant: a count now would stay for good
        if (m_gone || m_pc.is_disconnecting())
            return;
        if (m_reason == Reason::None && m_config.behaviour && watched())
            compare(now);
        if (m_reason != Reason::None && !m_pc.is_choked())
            m_pc.choke_this_peer();
    }

    void on_disconnect(lt::error_code const&) override
    {
        m_gone = true;
        if (m_handshakeMs == 0)
            return;
        const qint64 now = nowMs();
        // gone before the first tick: what it took starts the ledger
        if ((m_torrent->ledger || m_sent > 0) && m_reason == Reason::None && m_config.behaviour && watched())
            compare(now);
        if (m_torrent->ledger)
            m_torrent->ledger->closed(m_net, m_conn, now);
    }

private:
    [[nodiscard]] bool watched() const { return m_config.limits.localPeers || !isLocalPeer(m_address); }

    bool told()
    {
        m_bitfield = true;
        return false;
    }

    /// Bytes sent against the progress it reports.
    void compare(qint64 now)
    {
        const auto conn = m_pc.native_handle();
        BtProgressLedger* ledger = m_torrent->progress(m_config.limits);
        if (!conn || !ledger)
            return;
        // no bitfield at all: it has nothing
        constexpr qint64 kBitfieldMs = 20'000;
        std::optional<qint64> have;
        if (m_bitfield || now - m_handshakeMs > kBitfieldMs)
            have = qint64(conn->num_have_pieces()) * m_torrent->pieceLength;
        const auto finding = ledger->update(m_net, m_conn, std::exchange(m_sent, 0), have, now);
        if (!finding)
            return;
        auto& s = *m_torrent->state;
        {
            std::scoped_lock lock(s.mutex);
            // turned off meanwhile: no ban left behind
            if (!s.config.behaviour || m_torrent->exempt(s.config))
                return;
            constexpr std::size_t kMaxBans = 20'000;
            if (s.bans.size() >= kMaxBans)
                std::erase_if(s.bans, [now](const auto& b) { return b.second.until <= now; });
            s.bans[m_net] = {now + s.config.limits.banMs, describe(*finding)};
        }
        s.generation.fetch_add(1);   // its other connections, in every torrent
        if (!m_gone)
            judge(now);
    }

    void judge(qint64 now)
    {
        auto& s = *m_torrent->state;
        Reason reason = Reason::None;
        QString detail;
        m_generation = s.generation.load();
        m_seeding = m_torrent->seeding;
        m_private = m_torrent->isPrivate();
        m_banUntil = 0;
        bool behaviourWasOn = m_config.behaviour;
        {
            std::scoped_lock lock(s.mutex);
            m_config = s.config;
            const bool exempt = m_torrent->exempt(m_config);
            if (exempt)
                m_config.behaviour = m_config.clients = false;
            if (!exempt && watched()) {
                if (s.list && s.list->contains(m_address)) {
                    reason = Reason::IpList;
                } else if (const QString rule = m_config.clients ? clientRule() : QString(); !rule.isEmpty()) {
                    reason = Reason::Client;
                    detail = rule;
                } else if (const auto ban = s.bans.find(m_net); ban != s.bans.end()) {
                    if (ban->second.until > now) {
                        reason = Reason::Behaviour;
                        detail = ban->second.detail;
                        m_banUntil = ban->second.until;
                    } else {
                        s.bans.erase(ban);
                    }
                }
            }
        }
        // counted from the switch-on: what went out before was not matched to a progress
        if (m_config.behaviour && !behaviourWasOn)
            m_sent = 0;
        const Reason old = std::exchange(m_reason, reason);
        if (old == Reason::None && reason != Reason::None)
            cut();
        else if (old != Reason::None && reason == Reason::None)
            letIn();
        if (reason != Reason::None && reason != old)
            tell(reason, detail, now);
    }

    [[nodiscard]] QString clientRule() const
    {
        const lt::peer_id& id = m_pc.pid();
        return leecherClient(QByteArrayView(id.data(), static_cast<qsizetype>(id.size())), m_client, m_seeding);
    }

    /// Not interested as far as libtorrent knows: choked, its slot goes to another peer.
    void cut()
    {
        const auto conn = m_pc.native_handle();
        if (!conn || !m_pc.is_peer_interested())
            return;
        m_wants = true;
        m_cutting = true;
        conn->incoming_not_interested();
        m_cutting = false;
    }

    void letIn()
    {
        m_sent = 0;
        if (const auto conn = m_pc.native_handle(); conn && m_wants)
            conn->incoming_interested();
    }

    void tell(Reason reason, const QString& detail, qint64 now) const
    {
        auto& s = *m_torrent->state;
        constexpr qint64 kAgainMs = 3600 * 1000;
        {
            std::scoped_lock lock(s.mutex);
            if (s.told.size() > 4096)
                std::erase_if(s.told, [now](const auto& t) { return now - t.second >= kAgainMs; });
            const auto [it, first] = s.told.try_emplace({m_net, reason}, now);
            if (!first && now - it->second < kAgainMs)
                return;
            it->second = now;
        }
        if (!s.notify)
            return;
        const auto& ep = m_pc.remote();
        const QHostAddress host(QString::fromStdString(ep.address().to_string()));
        const QString ip = host.protocol() == QAbstractSocket::IPv6Protocol ? u'[' + host.toString() + u']' : host.toString();
        const lt::peer_id& id = m_pc.pid();
        s.notify({m_torrent->handle.info_hashes(), ip + u':' + QString::number(ep.port()),
                  m_client.isEmpty() ? QString::fromLatin1(QByteArray(id.data(), 8).toPercentEncoding()) : m_client,
                  reason, detail});
    }

    std::shared_ptr<GuardedTorrent> m_torrent;
    lt::peer_connection_handle m_pc;
    BtPeerAddress m_address;
    BtPeerAddress m_net;
    quint64 m_conn;
    BtUploadGuard::Config m_config;   ///< as of m_generation; checks off if exempt
    QString m_client;
    Reason m_reason = Reason::None;
    quint32 m_generation = 0;
    bool m_seeding = false;
    std::optional<bool> m_private;   ///< as judged
    bool m_wants = false;     ///< it is interested in us
    bool m_cutting = false;   ///< our own "not interested"
    bool m_bitfield = false;
    bool m_gone = false;
    qint64 m_handshakeMs = 0;
    qint64 m_banUntil = 0;
    qint64 m_sent = 0;   ///< not in the ledger yet
};

class GuardTorrent final : public lt::torrent_plugin {
public:
    explicit GuardTorrent(std::shared_ptr<GuardedTorrent> t) : m_torrent(std::move(t)) {}

    std::shared_ptr<lt::peer_plugin> new_connection(lt::peer_connection_handle const& pc) override
    {
        if (pc.type() != lt::connection_type::bittorrent || isI2pPeer(pc))
            return {};
        return std::make_shared<GuardPeer>(m_torrent, pc);
    }
    void on_state(lt::torrent_status::state_t st) override
    {
        m_torrent->seeding = st == lt::torrent_status::seeding || st == lt::torrent_status::finished;
    }
    void tick() override
    {
        // settings changed: a switched-off check forgets its counts
        const quint32 g = m_torrent->state->generation.load();
        if (g == m_torrent->ledgerGeneration)
            return;
        m_torrent->ledgerGeneration = g;
        std::scoped_lock lock(m_torrent->state->mutex);
        const auto& config = m_torrent->state->config;
        if (!config.behaviour || m_torrent->exempt(config))
            m_torrent->ledger.reset();
    }

private:
    std::shared_ptr<GuardedTorrent> m_torrent;
};

class GuardPlugin final : public lt::plugin {
public:
    explicit GuardPlugin(std::shared_ptr<BtUploadGuard::State> s) : m_state(std::move(s)) {}

    std::shared_ptr<lt::torrent_plugin> new_torrent(lt::torrent_handle const& h, lt::client_data_t) override
    {
        auto t = std::make_shared<GuardedTorrent>();
        t->state = m_state;
        t->handle = h;
        return std::make_shared<GuardTorrent>(std::move(t));
    }

private:
    std::shared_ptr<BtUploadGuard::State> m_state;
};

} // namespace

BtUploadGuard::BtUploadGuard(Notify notify)
    : m_state(std::make_shared<State>())
{
    m_state->notify = std::move(notify);
}

std::shared_ptr<lt::plugin> BtUploadGuard::plugin() const
{
    return std::make_shared<GuardPlugin>(m_state);
}

void BtUploadGuard::configure(const Config& config) const
{
    {
        std::scoped_lock lock(m_state->mutex);
        const Config& old = m_state->config;
        if (old.behaviour == config.behaviour && old.clients == config.clients && old.skipPrivate == config.skipPrivate
            && old.limits.localPeers == config.limits.localPeers && old.limits.graceMs == config.limits.graceMs
            && old.limits.banMs == config.limits.banMs && old.limits.minTorrentSize == config.limits.minTorrentSize)
            return;
        m_state->config = config;
        if (!config.behaviour)
            m_state->bans.clear();
    }
    m_state->generation.fetch_add(1);
}

void BtUploadGuard::setList(BtAddressSet list) const
{
    {
        std::scoped_lock lock(m_state->mutex);
        if (!m_state->list && list.isEmpty())
            return;
        m_state->list = list.isEmpty() ? nullptr : std::make_shared<const BtAddressSet>(std::move(list));
    }
    m_state->generation.fetch_add(1);
}

} // namespace eMule::bt
