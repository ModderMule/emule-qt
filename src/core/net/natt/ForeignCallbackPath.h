#pragma once
/// @file ForeignCallbackPath.h
/// @brief Foreign callback: ask a LowID source's own server, where we are not logged in.
///
/// Agreed in andrey23127/ed2k-server#40. The source's server and LowID come from source
/// exchange, server answers or saved sources. When that server announces UDP flag
/// 0x100000 we send it 0xA6 <target id 4><0 4><our crypt 1><our hash 16>, obfuscated with
/// the UDP key it gave our IP in a status ping (the key proves our address), to its
/// obfuscation port. It wakes the target with 0x37 (requester ID 0; our hash, 0x80 set,
/// to a target with 0x100000 when both use the crypt layer, eNode-go#4, so the target can
/// key its punches) and, once the target's 0x9F gives it
/// the target's port (or after 3 s, with the last port it knows), sends us
/// 0xA7 <ip 4><udp port 2><target id 4><crypt 1><hash 16>, obfuscated with the same key.
/// 0.9.86 always sends the hash (0x80 = use the crypt layer); parseNotice reads it by length. One server, no sweep: no flag = this path does not serve the peer.
///
/// IPv6 (ed2k-server#70): two NATs that map a port per destination defeat the IPv4 punch,
/// while over IPv6 only firewalls need opening. A LowID requester still not connected 6 s
/// after the first 0xA6 sends the same one to the server's IPv6, when its 0xA3 offers that.
/// The 0xA7 from there has 45 bytes: IPv4 endpoint 0, + <target ipv6 16><udp6 2>.
///
/// A server outside our list is used only with pref natDialUnlistedServers (default on),
/// after one obfuscated status ping confirmed it (UnlistedServers).

#include "net/natt/LugdunumNatPath.h"

namespace eMule::natt {

class ForeignCallbackPath final : public LugdunumNatPath {
public:
    static constexpr uint32 kMaxForeignRequests = 3;   // 5 s apart, inside the server's 19 s

    static constexpr uint64 kIPv6DelayMs = 6000;       // the server's 3 s wait, then our IPv4 dial

    using LugdunumNatPath::LugdunumNatPath;

    [[nodiscard]] PathKind kind() const override { return PathKind::ForeignCallback; }
    [[nodiscard]] bool canServe(const PeerInfo& peer) const override;
    /// Only a server already known to announce 0x100000 (no status ping).
    [[nodiscard]] bool canServeKnown(const PeerInfo& peer) const override;
    void repeat(Attempt& attempt) override;
    bool handleServerTcp(uint8 /*opcode*/, const QByteArray& /*payload*/) override { return false; }

protected:
    [[nodiscard]] bool canRequest() const override { return true; }
    [[nodiscard]] std::optional<RequestRoute> requestRoute(const Attempt& attempt) override;
    void refreshKey(const Attempt& attempt) override;
    [[nodiscard]] std::optional<uint32> noticeKey(const Endpoint& from) const override;
    /// Obfuscated only: the key ties the answer to the server we asked.
    [[nodiscard]] bool plainNotices() const override { return false; }
    void onNotice(const Endpoint& from, const uint8* data, uint32 size) override;

private:
    /// The peer's server: IPv4, not ours, a LowID there.
    [[nodiscard]] bool foreignPeer(const PeerInfo& peer) const;
    [[nodiscard]] bool serves(const PeerInfo& peer, bool probe) const;
    /// The IPv6 request next to the IPv4 one, also while its punch runs.
    void repeatIPv6(Attempt& attempt);
    /// @p attempt asked the server at @p from (either family).
    [[nodiscard]] bool asked(const Attempt& attempt, const Address& from) const;
    void onIPv6Answer(Attempt& attempt, const CallbackNotice& notice);
};

} // namespace eMule::natt
