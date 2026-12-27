# Reachability watch (#156)

Port opens after start (VPN / ISP enables a fresh mapping 0–30 min late) → login got LowID, Kad
firewalled, nothing rechecked. Not MFC.

Pref `reachabilityWatch` (default **off**), Options → Server → Miscellaneous:
"Recheck a Low ID when the port opens later". Off = none of the below runs.

## Steps
While eD2K LowID or Kad TCP firewalled (not Kad LAN mode): 2, 10, 30, 60 min after that started,
then stop (normal hourly Kad check stays).
- Kad firewall recheck if Kad firewalled
- website eD2K port test if LowID and we expect to be reachable: port mapped by UPnP/PCP/NAT-PMP,
  or HighID / Kad open in the last 7 days (`lastHighIdAt`). Keeps always-firewalled users off the site.

Restart on network / interface change and on a changed mapped TCP port.

## Evidence → action
| evidence | where |
|---|---|
| Kad TCP firewalled → open (2 fresh acks) | `Kademlia::tcpPortOpened` |
| Kad UDP check passed | `UDPFirewallTester::isOpenAndVerified()` turns true. Hint only: asks the server, is not kept as TCP port evidence |
| direct inbound TCP from outside (`AppContext::isOutsideIPv4`: public IPv4, not our own public IP, not in an attached subnet) | `ClientReqSocket::checkHelloFirst` → `AppContext::noteInboundIPv4Peer` (NAT-T links and the login test excluded) |
| port test TCP open (IPv4 target only: open IPv6 says nothing about the HighID) | `PortTestApi::tcpVerdict(..., 4)` |

A Kad TCP ack counts only from outside too, and only over a connection the peer opened (no NAT-T link,
none we dialed).

Without the pref, an inbound peer still rechecks a LowID within 10 min of the start or a network change
(`ServerConnect::notePortReachable`): macOS holds inbound of a new binary until its firewall prompt is answered.

Action: LowID → `ServerConnect::requestHighIdRecheck`; Kad firewalled → recheck (≥ 120 s apart).

## HighID recheck (ServerConnect)
- server sets TCP flag `0x800000` (eNode-go after v0.5.20): send `OP_RECHECKFIREWALL 0x27 <tcpPort u16>`
  on the live session; server re-runs its dial-back and answers with a fresh `OP_IDCHANGE`
  (HighID or same LowID). ≥ 2 min apart; answer timeout 30 s.
- other servers: background re-login to the same address (handover machinery, reason
  `HighIdRecheck`), live session kept until the new one logs in. ≥ 10 min apart.
- IPv6 session (moved there by "prefer IPv6 on LowID"): only IPv4 gets a HighID, so no opcode —
  background re-login over the server's IPv4 (≥ 10 min apart). HighID → stays on IPv4; LowID →
  back to IPv6 in the background, as after a login. Server without IPv4: no recheck.
  Close-first keeps our public IPv4 (an IPv6 login never reports one), else the website port
  test runs without it.
- session takeover (eNode-go after v0.5.21): the per-login `ST_NATT_TOKEN 0xAC` (hash16, same
  token ed2k-server issues for the 0x9F proof; eNode-go gives every session one). Every handover
  login sends it back as login tag `0xAC` → server replaces the live session, any family
  (IPv4 ⇄ IPv6, also behind NAT66), no gap. Not sent from an obfuscated session over a plain
  login: ed2k-server ignores the tag and keeps that token live. Token takeover keeps the old session's
  IPv6 registered when the new login advertises none. Older eNode-go: refused → close-first,
  offline ~2 s. eNode-go closes the old session just before it answers the new login: the
  client keeps that closed socket as the live session until the answer (sends dropped), so
  it never shows offline; a failed handover login then drops it and reconnects. Spec: eNode-go `docs/server-client-communication.md` § Session takeover.
  Live test: `EMULE_LIVE_ENODE_PORT=<port> tst_ServerConnect live_enodeTakesOverBothFamiliesByToken`
  (eNode-go dual-stack on loopback).
- parked token (#318): a live session we drop (interface lost, disconnect, socket error) keeps
  its token per list entry for 1 h (eNode-go `tcp.disconnectTimeout` default). The server may never
  see that close, and its stale probe gets no reset from a dead path → "Already connected from
  another session" until the idle timeout. The next ordinary login to that entry sends the token
  back → takeover from the new address. Same obfuscation rule; never to another server; dropped
  once that entry accepts a login. Live test: `live_enodeTakesOverDroppedSessionByToken` (a relay
  keeps the server side open after the client drops, re-login comes over IPv6).
- each recheck that keeps a LowID doubles the gap, up to 4×.
- mid-session `OP_IDCHANGE` on the live socket: no smart-LowID bounce, no IPv6 move.
- handover login and pending opcode count for `awaitingTestFromIP` (crypt-required lets the
  server's plain dial-back in) and relax the accept limit (`ListenSocket::serverIsConnecting`).
- mapped port changed: recheck even with a HighID (server learns the new port).

## Server extension (eNode-go)
`ed2k/firewallrecheck.go`. Config `tcp.firewallRecheck` (default true),
`tcp.firewallRecheckInterval` (120 s). Throttled / in flight → no reply. Promotion frees the LowID,
drops its NAT-T state, rewrites client row + source stamps (`Storage.UpdateClient`). HighID never
demoted. Spec: eNode-go `docs/server-client-communication.md`.

## Website port test (`proto=ed2k`)
`PortTestRunner` network 3 (IPC TestPorts too; Test Ports buttons use it, browser page as fallback).
Sends `hash` = user hash when obfuscation is supported → plugin ≥ 1.6.0 dials obfuscated
(RC4 client handshake), so a core that requires encryption answers. Without `hash`: plain.
Plain dial refused by require-crypt (`bad_reply`/`rejected`) = unknown, not closed.
IP filter (#266): first `GET porttest/source` (plugin ≥ 1.9.0) → server's egress `ip4[]`/`ip6[]`;
`PortTestGate` lets them past the filter (TCP accept + client UDP) until the reply (≤ 50 s). Other
filter hits meanwhile → result `filterHits`; exempted server addresses the filter matches →
`serverFiltered`. Plugin ≥ 1.9.0: link closed before a byte = `dropped` (unknown, not closed).
Every result and error of the three tests has `listeners` [{address, port, tcp}]: the sockets open now.
BitTorrent also `configuredPort`: where it is in use, libtorrent opens the next port on that address only (#340).
