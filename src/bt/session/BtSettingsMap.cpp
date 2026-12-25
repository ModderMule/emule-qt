#include "session/BtSettingsMap.h"

#include <libtorrent/address.hpp>
#include <libtorrent/alert.hpp>
#include <libtorrent/config.hpp>
#include <libtorrent/fingerprint.hpp>

#include <algorithm>
#include <cstdlib>
#include <limits>

// libtorrent's `i2p` build option; off = the I2P settings below do nothing
static_assert(TORRENT_USE_I2P, "libtorrent built without I2P");

namespace lt = libtorrent;

namespace eMule::bt {

lt::settings_pack BtSettingsMap::toPack(const BtSettings& s)
{
    lt::settings_pack p;
    p.set_str(lt::settings_pack::listen_interfaces, listenInterfaces(s));
    p.set_str(lt::settings_pack::outgoing_interfaces, outgoingInterfaces(s));
    p.set_bool(lt::settings_pack::enable_dht, s.dht);
    // LSD binds 0.0.0.0:6771 whatever listen_interfaces says: off while an interface is
    // selected, unless asked for
    p.set_bool(lt::settings_pack::enable_lsd, s.lsd && (s.bindAddresses.isEmpty() || s.lsdWhenBound));
    // the app's PortMapper maps the port (research doc §7.5)
    p.set_bool(lt::settings_pack::enable_upnp, false);
    p.set_bool(lt::settings_pack::enable_natpmp, false);

    p.set_int(lt::settings_pack::download_rate_limit, rateBytes(s.maxDownloadKb));
    p.set_int(lt::settings_pack::upload_rate_limit, rateBytes(s.maxUploadKb));
    // limits count protocol bytes only, as eD2K's do: with overhead on, a fast download's
    // TCP ACKs ate the whole upload share and nothing was uploaded (#87)
    p.set_bool(lt::settings_pack::rate_limit_ip_overhead, false);
    // most 16 KiB block requests in flight to one peer. libtorrent sizes the queue to
    // rate * request_queue_time (3 s) and caps it here: the default 500 caps a peer at
    // ~2.7 MB/s and posts outstanding_request_limit_reached each second. 1500 = ~8 MB/s
    p.set_int(lt::settings_pack::max_out_request_queue, 1500);
    // blocks read ahead while checking: the default 256 (4 MiB) left the disk idle between
    // pieces; 32 MiB as qBittorrent (#152)
    p.set_int(lt::settings_pack::checking_mem_usage, 2048);
    p.set_int(lt::settings_pack::active_downloads, std::max(1, s.maxActiveDownloads));
    p.set_int(lt::settings_pack::active_seeds, std::max(0, s.maxActiveSeeds));
    p.set_int(lt::settings_pack::active_limit, std::max(1, s.maxActiveDownloads) + std::max(0, s.maxActiveSeeds));
    p.set_int(lt::settings_pack::connections_limit, std::max(2, s.maxConnections));
    // upload slots of the fixed-slot choker (libtorrent's default); -1 = no limit, as qBittorrent
    p.set_int(lt::settings_pack::unchoke_slots_limit, s.maxUploads > 0 ? s.maxUploads : -1);
    // libtorrent gives each connecting peer 5 whole pieces (BEP 6 allowed fast) without a
    // slot: every peer was uploaded to, whatever the slot limits
    p.set_int(lt::settings_pack::allowed_fast_set_size, 0);
    // as qBittorrent: libtorrent's round robin takes the slot of a fast peer after a minute,
    // and its peer_proportional throttles TCP while uTP peers are active (#330)
    static_assert(lt::settings_pack::round_robin == 0 && lt::settings_pack::fastest_upload == 1
                  && lt::settings_pack::anti_leech == 2);
    static_assert(lt::settings_pack::prefer_tcp == 0 && lt::settings_pack::peer_proportional == 1);
    p.set_int(lt::settings_pack::seed_choking_algorithm, std::clamp(s.seedChokingAlgorithm, 0, 2));
    p.set_int(lt::settings_pack::mixed_mode_algorithm, std::clamp(s.mixedModeAlgorithm, 0, 1));
    // the session's end waits for this; libtorrent's default 5 s held nearly every quit
    p.set_int(lt::settings_pack::stop_tracker_timeout, std::max(0, s.stopTrackerTimeoutSecs));
    if (s.diskThreads > 0)
        p.set_int(lt::settings_pack::aio_threads, s.diskThreads);
    // off = the first working tracker per tier, the rest stay "not contacted".
    // On = every tracker, as qBittorrent, BiglyBT and Tixati (#144)
    p.set_bool(lt::settings_pack::announce_to_all_trackers, s.announceToAll);
    // every tier always, as qBittorrent: libtorrent's default stops at the first working
    // tier, and most torrents put each tracker in a tier of its own (#147)
    p.set_bool(lt::settings_pack::announce_to_all_tiers, true);
    // 0 = on hold at once, also torrents started meanwhile (fix-hold-trackers.patch)
    p.set_int(lt::settings_pack::active_tracker_limit,
              s.holdTrackers ? 0 : lt::default_settings().get_int(lt::settings_pack::active_tracker_limit));

    int policy = lt::settings_pack::pe_enabled;
    if (s.encryption == 1)
        policy = lt::settings_pack::pe_forced;
    else if (s.encryption == 2)
        policy = lt::settings_pack::pe_disabled;
    p.set_int(lt::settings_pack::out_enc_policy, policy);
    p.set_int(lt::settings_pack::in_enc_policy, policy);
    p.set_int(lt::settings_pack::allowed_enc_level, lt::settings_pack::pe_both);

    if (!s.userAgent.isEmpty())
        p.set_str(lt::settings_pack::user_agent, s.userAgent.toStdString());
    p.set_str(lt::settings_pack::peer_fingerprint, lt::generate_fingerprint("EQ", s.versionMajor, s.versionMinor, s.versionRevision));

    // I2P. No SAM yet (router starting or failed, or I2P off): a bridge nothing answers on
    // loopback port 0, never an empty hostname. Empty, libtorrent fetches .i2p trackers as
    // plain HTTP: a DNS lookup of the .i2p name, and the announce in clear if anything
    // resolves it. With a bridge set they wait for it; libtorrent retries it with backoff
    // 1 s doubling to 5 min (fix-i2p-reconnect-backoff.patch, unpatched 2.1.2 retries every 1 s).
    // Mixed only while I2P is on: with it off an I2P torrent waits rather than going clearnet
    const bool sam = s.hasSam();
    p.set_str(lt::settings_pack::i2p_hostname, sam ? s.i2pSamHost.toStdString() : std::string("127.0.0.1"));
    p.set_int(lt::settings_pack::i2p_port, sam ? s.i2pSamPort : 0);
    p.set_bool(lt::settings_pack::allow_i2p_mixed, s.i2pEnabled && s.i2pMixed);
    const int length = std::clamp(s.i2pTunnelLength, 1, 7);
    const int quantity = std::clamp(s.i2pTunnelQuantity, 1, 16);
    p.set_int(lt::settings_pack::i2p_inbound_length, length);
    p.set_int(lt::settings_pack::i2p_outbound_length, length);
    p.set_int(lt::settings_pack::i2p_inbound_quantity, quantity);
    p.set_int(lt::settings_pack::i2p_outbound_quantity, quantity);

    applyProxy(p, s);

    // narrow: the log categories are a firehose (research doc §5.2)
    lt::alert_category_t mask = lt::alert_category::error | lt::alert_category::status | lt::alert_category::storage
                                | lt::alert_category::tracker | lt::alert_category::performance_warning
                                | lt::alert_category::dht | lt::alert_category::ip_block
                                // piece_finished_alert, for an ed3k join
                                | lt::alert_category::piece_progress
                                // file_completed_alert: a torrent's complete files are shared before it ends
                                | lt::alert_category::file_progress;
    // Torrent Verbose + peer connect log: connect failures, disconnects, peer errors
    if (s.peerConnectLog)
        mask |= lt::alert_category::connect | lt::alert_category::peer;
    p.set_int(lt::settings_pack::alert_mask, static_cast<int>(static_cast<std::uint32_t>(mask)));
    return p;
}

void BtSettingsMap::applyProxy(lt::settings_pack& p, const BtSettings& s)
{
    using K = BtSettings::ProxyKind;
    const bool auth = !s.proxyUser.isEmpty();
    int type = lt::settings_pack::none;
    if (!s.proxyHost.isEmpty() && s.proxyPort != 0) {
        switch (s.proxyKind) {
        case K::Socks4:
            type = lt::settings_pack::socks4;
            break;
        case K::Socks5:
            type = auth ? lt::settings_pack::socks5_pw : lt::settings_pack::socks5;
            break;
        case K::Http:
            type = auth ? lt::settings_pack::http_pw : lt::settings_pack::http;
            break;
        case K::None:
            break;
        }
    }
    p.set_int(lt::settings_pack::proxy_type, type);
    p.set_str(lt::settings_pack::proxy_hostname, type == lt::settings_pack::none ? std::string() : s.proxyHost.toStdString());
    p.set_int(lt::settings_pack::proxy_port, type == lt::settings_pack::none ? 0 : s.proxyPort);
    p.set_str(lt::settings_pack::proxy_username, auth ? s.proxyUser.toStdString() : std::string());
    p.set_str(lt::settings_pack::proxy_password, auth ? s.proxyPassword.toStdString() : std::string());
    // peers, trackers and web seeds through it; names resolved by the proxy (no DNS leak)
    p.set_bool(lt::settings_pack::proxy_peer_connections, true);
    p.set_bool(lt::settings_pack::proxy_tracker_connections, true);
    p.set_bool(lt::settings_pack::proxy_hostnames, true);
    p.set_str(lt::settings_pack::dht_bootstrap_nodes,
              !dhtNamesAllowed(s) ? std::string() : lt::default_settings().get_str(lt::settings_pack::dht_bootstrap_nodes));
}

bool BtSettingsMap::dhtNamesAllowed(const BtSettings& s)
{
    using K = BtSettings::ProxyKind;
    if (s.proxyHost.isEmpty() || s.proxyPort == 0 || s.proxyKind == K::None)
        return true;
    // only SOCKS5 carries UDP: with the others the DHT sends nothing.
    // SOCKS5: only when there are no saved nodes to start from
    return s.proxyKind == K::Socks5 && s.dhtLookup;
}

void BtSettingsMap::dropDhtNames(lt::add_torrent_params& atp)
{
    std::erase_if(atp.dht_nodes, [](const auto& node) {
        lt::error_code ec;
        const auto addr = lt::make_address(node.first, ec);
        // Windows takes short forms too: "10" is 0.0.0.10 there
        return ec || (addr.is_v4() && addr.to_string() != node.first);
    });
}

bool BtSettingsMap::dhtNodesExpired(qint64 seenSecs, qint64 nowSecs, int maxAgeDays)
{
    // a stamp far ahead (clock was wrong) counts as old too
    return seenSecs <= 0 || std::abs(nowSecs - seenSecs) >= qint64(std::max(0, maxAgeDays)) * 86400;
}

int BtSettingsMap::rateBytes(quint32 kb)
{
    const qint64 bytes = qint64(kb) * 1024;
    return static_cast<int>(std::min<qint64>(bytes, std::numeric_limits<int>::max()));
}

std::string BtSettingsMap::listenInterfaces(const BtSettings& s)
{
    // blocked: no listen socket, so no DHT, tracker or peer traffic either
    if (s.networkBlocked)
        return {};
    const std::string port = std::to_string(s.listenPort);
    if (s.bindAddresses.isEmpty())
        return "0.0.0.0:" + port + ",[::]:" + port;
    std::string out;
    for (const QString& a : s.bindAddresses) {
        if (!out.empty())
            out += ',';
        const std::string ip = a.toStdString();
        out += a.contains(QLatin1Char(':')) ? "[" + ip + "]:" + port : ip + ":" + port;
    }
    return out;
}

std::string BtSettingsMap::outgoingInterfaces(const BtSettings& s)
{
    if (s.networkBlocked || s.bindAddresses.isEmpty())
        return {};
    return s.bindAddresses.join(QLatin1Char(',')).toStdString();
}

} // namespace eMule::bt
