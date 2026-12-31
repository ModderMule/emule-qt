# LowID-to-LowID rendezvous (NAT traversal signalling)

Status 2026-10-26 (direct UDP path, Kad `nat` tag, LowID source exchange; foreign callback added, `PR_NAT` cross-server sweep retired, ed2k-server#40;
`0x9F` session token and crypt "require" on the foreign path 2026-11-01, ed2k-server 0.9.87;
`0x9F` token proof 2026-11-06, ed2k-server 0.9.88;
[foreign callback over IPv6](#over-ipv6-ed2k-server70) 2026-12-31, ed2k-server 0.9.92, emule-qt#363;
QUIC data path since 2026-10-25; [failure frame](#failure-frame) `0xB2`/`0x04` 2026-12-08, emule-qt#313): implemented in `src/core/net/natt/`. Two LowID peers learn each other's
public UDP endpoint from an introducer, open their NAT mappings with `OP_HOLEPUNCH`, and swap
IPv6 addresses over the opened path. With IPv6 on both sides the target then dials the
requester over ordinary TCP/IPv6. Otherwise the requester dials the QUIC NAT-T transport
(`0xB2`/`0x01`, eMuleAI's dialect) over the punched UDP path, see [natt-quic.md](natt-quic.md)
(2026-10-25). Since 2026-10-27 QUIC goes first when the introducer gave the peer's IPv6 UDP
endpoint (`PR_NAT` `SYNC_IPV6`), and QUIC follows a TCP/IPv6 dial that did not connect.

Live-tested 2026-10-21 with all three servers: ed2k-server 0.9.84, eNode-go `PR_NAT` and
Lugdunum eserver 17.15, each introducing two LowID daemons that then transfer a 25 MiB file
over IPv6 (MD5-verified). The repeatable rig is `docker/natt/natnet.py`, see
[Live rig](#live-rig). The Kad buddy path is live-tested with `docker/kad/kadnet.py --nat-test`.

Before this, a LowID source was dropped while we were firewalled, and a LowID-to-LowID pair
ended in `LowToLowIP`.

## Introducers

Six paths, tried in this order for a source we want to download from:

| Path | Used when | Wire |
| --- | --- | --- |
| ed2k-server 0.9.84+, eNode-go | our server sets `OP_IDCHANGE` flag `0x20000`, the peer is a LowID on it | TCP `0x60`/`0x61`/`0x62`, UDP keepalive `0x9F` |
| Lugdunum eserver 17.x, eNode-go | flag `0x1000` **and** a 24-byte `OP_IDCHANGE`, plus the server UDP key, an odd target ID, and an IPv4 session | server UDP `0xA6` out, UDP `0xA7` / TCP `0x37` in |
| eNode-go `PR_NAT` | flag `0x40000`, or `0x200000` when our login carried it; the peer is on our server and its user hash is known | UDP protocol `0xF1` to the `ST_NAT_PORT` (default 2004) |
| Foreign callback | the peer is a LowID on **another** server, which announces UDP status flag `0x100000` | server UDP `0xA6` with our ID 0 to that server, UDP `0xA7` back |
| Kad serving buddy | the source has a serving buddy, Kad connected | `OP_REASKCALLBACKUDP` with an embedded `OP_RENDEZVOUS` |
| Direct UDP (no introducer) | Kad type 6 source with QUIC bit (`TAG_ENCRYPTION` `0x40` or `nat` `0x01`), QUIC runs here | `OP_DIRECTCALLBACKREQ` with option `0x40` to the source's Kad endpoint |

All UDP leaves the client UDP socket, so every introducer sees the mapping the peer must punch.

eNode-go (since 2026-10-25) sets both `0x1000` and `0x40000`. There `PR_NAT` goes before
Lugdunum whenever it can serve the peer, that is when the peer's hash is known: it is faster
and not IPv4-only. A version that also sets `0x20000` (`natTraversal.holePunch`) is asked the
ed2k-server way first, which aMule peers answer too; the two others remain the fallback.
Lugdunum serves the hashless `OP_FOUNDSOURCES` rows. On any server, a
requester whose path produced no endpoint within 45 s moves to the next path that can serve
the peer; the peer is marked failed only when none is left.

The 24-byte `OP_IDCHANGE` is also the proof that our own login carried `0x1000` and crypt
support: both servers answer 24 bytes only then. So a public IPv6 that became confident
after login, or a crypt layer that is off, never leads to a request the server would drop.

### ed2k-server

Spec: the ed2k-server README, "Implementing a compatible client".

- Login: tag `CT_EMULE_UDPPORTS` (`0xF9`) = `(kadPort << 16) | udpPort` whenever the feature is on.
- Keepalive: `0xE3 0x9F <user hash 16>` every 60 s from the client UDP socket to the server's
  TCP port + 4, plain (obfuscated on an extension server, below), while logged in to a
  `0x20000` server. The server trusts the observed
  port for 600 s.
- Request: `0x60 <target id 4><our udp port 2>`, re-sent every 10 s (3 times) until an answer.
- Answer to both sides: `0x61 <ip 4><tcp 2><udp 2><hash 16><role 1>[<peer id 4>]` (30 and
  36 bytes on an extension pair, below and [§ Split TCP/UDP address](#split-tcpudp-address-ed2k-server40)). `peer id`
  (0.9.84+) is read only when the payload has 29 bytes or more. A requester matches it by that
  ID, else by hash, else the single request in flight. Any other `0x61` makes us the target.
  Both sides punch. The role byte is advisory here; only a 30-byte `0x61` (below) makes it binding.
- `0x62 <target id 4><reason 1>` ends the request.

#### Hole-punch extension (`0x100000`, ed2k-server 0.9.85+)

Agreed in andrey23127/ed2k-server#39. It applies when the server sets `0x100000` in
`OP_IDCHANGE` and both clients logged in with `0x100000 | 0x1000`; we always send the two
together. Any other pair gets the plain flow above.

- Keepalive: on such a server, server-key obfuscated to the server's UDP obfuscation port
  (as `0xA6`) once we hold a key received in this login session; plain until then (a key
  from `server.met` or an earlier session never counts: the server may have rotated its
  seckey, or our UDP left from another address). After the first obfuscated one the
  server ignores plain ones for the session, so we never go back to plain: without a key the
  keepalive is skipped and a new key requested.
- Session token (0.9.87): each session that may send `0x9F` (`0x100000`, `0x1000`, or a UDP
  port in `0xF9`) gets 16 random bytes in `OP_SERVERIDENT`, tag `ST_NATT_TOKEN` (`0xAC`, hash
  type), new on every login; a `0x100000` session gets that ident at login. We then send
  `0x9F <user hash 16><token 16>`, always plain to TCP + 4 (periodic, with `0x60`, and in
  bursts), which the server believes from any address, also after obfuscated ones: its
  source endpoint is what peers get in `0x61`/`0xA7`. Never obfuscated: the server decodes
  with `IPObfuscate(seckey, source ip)`, and a VPN or carrier NAT with a new exit per flow
  sends the stat ping and the `0x9F` from different addresses, so none would decode
  (ed2k-server#40, 2026-11-04). A wrong token is ignored; without one nothing changes. So:
  - carrier NAT with TCP and UDP on different public IPv4s: the periodic `0x9F` goes on. Only
    without a token is it paused while Kad sees our UDP on another IPv4 than the server
    reports for the TCP session (the server would drop each one).
  - IPv6 session: the token `0x9F` goes plain to the server's IPv4 (TCP + 4; the UDP key
    belongs to an IPv4 session), so we may send `0x60` and get no `0x62` reason 5. Needs the
    server's IPv4 (dual-stack row); without it, or without a token, no `0x60` as before.
- Proof (0.9.88): the server adds `ST_NATT_PROOF` (`0xA9`, u32 = 1) next to the token. We then
  send `0x9F <user hash 16><counter u32 LE><mac 16>` (36 bytes) instead of the token form,
  mac = first 16 bytes of HMAC-SHA256 keyed with the token over `user hash ‖ counter LE`.
  Same rules as the token form (plain to TCP + 4, from any address), but the token never goes
  on UDP and a captured `0x9F` can't be replayed: the counter must rise within the login
  (ours rises for the whole run, never reset). Without the tag we keep the 32-byte token form.
- IPv6 (ed2k-server#69, also eNode-go): tag `ST_NATT_IPV6` (`0xA7`, u8), used when bit `0x01`
  is set next to the proof tag and the server's IPv6 (`0xAF` or `0xAE`), and we have a public
  IPv6. The periodic proof `0x9F` then also goes to the server's IPv6, TCP + 4, plain, at least
  3 s after an IPv4 one: both share the counter, and one overtaking the other would be taken as
  a replay. It fills a slot of its own on the server. When both peers have one, the `0x61` has
  54 bytes: the 36-byte form (own endpoint zero when unknown) `+ <peer ipv6 16><peer udp6 2>`.
  We punch and arm QUIC on both families. An IPv6-only pair has peer IPv4 0 and uses the IPv6
  endpoint alone, so an IPv6 session may send `0x60` without knowing the server's IPv4. Bit
  `0x02` (obfuscated server UDP over IPv6) is not used here: the proof goes plain, as on IPv4.
  Only the [foreign callback over IPv6](#over-ipv6-ed2k-server70) needs it.
- Requester: one `0x9F` right before each `0x60`, so the server has our fresh port.
- Target: the server wakes us with Lugdunum's `0x37`, byte-identical. We punch towards its
  endpoint at once, send `0x9F` at 0, 0.5 and 1 s (100 ms timer) and do not dial yet.
- The `0x61` that follows is 30 bytes: `peer_crypt(1)` appended, the peer's
  `(CT_SERVER_FLAGS >> 9) & 7` (support, request, require = `CONNECT_OPT_CRYPT_*`).
  Role `0` dials (at once, also as requester), role `1` never dials and waits.
- `peer_crypt` (and the crypt byte of a `0x37`/`0xA7`) decides obfuscation from the first
  packet: punch and handoff are obfuscated iff the peer supports it, and the TCP dial uses the
  same bits. A pair where one side requires what the other can't do fails at once.
- No `0x61` within 4 s of a `0x37`: it came from a plain `0xA6` (a Lugdunum-only requester), so
  we answer with the reciprocal `0xA6` and go on as a Lugdunum target. Not for a `0x37` naming
  requester ID 0 (a [foreign callback](#foreign-callback-0x100000)): there is no ID to name,
  so we just punch on.

### Lugdunum

Details and live captures: `lugdunum-nat-callback.local.md`.

- Login bit `0x1000` only while we have a data path: a confident public IPv6 (TCP handoff) or
  the QUIC transport. The server then returns LowID sources to us.
- Request: `0xE3 0xA6 <target id 4><our id 4>`, obfuscated with the server UDP key, to the
  server's UDP obfuscation port. eserver ignores it in plaintext. Repeated every 5 s.
- Notice: UDP `0xA7` (obfuscated with the same key, from the server's IP) or TCP `0x37`:
  `<ip 4><udp port 2 LE><requester id 4><flags 1>[<hash 16>]`. eserver appends the hash exactly
  when it sets `0x80`; we read it by length.
- The requester hears nothing back, so the target sends its own `0xA6` naming the requester
  (mutual callback). The requester gets that as a `0xA7` with the target's endpoint.
- A notice naming requester ID 0 comes from a requester logged in elsewhere (foreign
  callback). We send no `0xA6` for it, which would name nobody; it goes to the wake-up
  handling below.
- A notice naming our own ID only reflects our mapped port and is ignored.
- No `0xA6` for an even-LowID target: callback-capable clients always get an odd LowID.
- The UDP key and obfuscation port come from the first stat ping, a few seconds after the
  LowID sources. A request waits for them and asks for that ping at once; after 3 unanswered
  requests it asks for a fresh key once, because a restarted eserver ignores the old one
  without a word. Both are read from the server list entry: the session's copy of the
  server is never updated by a stat ping.
- eserver returns LowID sources only to requesters it counts as eMule, which needs the user
  hash markers (byte 5 = `0x0E`, byte 14 = `0x6F`).

### eNode-go `PR_NAT`

Spec: `eNode-go/docs/pr-nat-rendezvous-spec.md`.

- Frame `<0xF1><size 4 LE = payload + 1><opcode 1><payload>`; endpoints are big-endian.
- While logged in to a `0x40000` server and firewalled: `REGISTER 0xE4 <hash 16>` per family
  (IPv6 too when both sides have one), every 5 s until acked (after 6 unanswered, one a
  minute: a refused REGISTER gets no answer). The ack (`0xE4 <port BE><ip4>`,
  `0xEC <port BE><ip6>`, IPv6 ack only over IPv6) names the server's preferred endpoint; we
  send that family's later traffic there and accept frames from it (eNode-go: 2004 → its
  main UDP port 5559). All-zero parts keep the default. Then `KEEPALIVE 0xE6` every 60 s
  (server TTL 90 s; 30 s on eNode-go v0.5.1 and older). After 65 s without a `PING` (or ack),
  one unanswered keepalive, we register again, at the default endpoint: the server lost the
  registration or our NAT moved us to another port. A server change or logout drops the
  learned endpoint. The 60 s keepalive also holds our NAT mapping open: RFC 4787
  (REQ-5) asks NATs to keep an idle UDP mapping for at least 2 minutes, but some home routers
  drop it after 30–60 s, and then a late `SYNC` may not reach us. The wake-up opens a fresh
  mapping each time.
- Wake-up: our login sets `0x200000` whenever NAT traversal is on (`0x1000` still needs a
  data path at login: a trusted public IPv6 or the QUIC transport). A wake that comes while we have no data path is ignored. On a server that also sets flag
  `0x200000` we keep **no** registration. The server sends TCP `OP_NAT_WAKE 0x46 <families 1>`
  (`0x01` IPv4, `0x02` IPv6) when a peer asks for us, and we `REGISTER` once per family, IPv6
  first. As requester we send the `SYNC2` over IPv6 when we can and `REGISTER` over IPv4 just
  before it. An empty `OP_OFFERFILES` after 20 min of TCP silence replaces the keepalives as
  session activity (eNode-go closes a session after 3600 s without any).
- Request: `SYNC2 0xE9 <our hash 16><connAck 4><peer hash 16>`, up to 3 times.
- Both sides get `SYNC 0xE1` / `SYNC_EX 0xE7` (IPv4) or `SYNC_IPV6 0xED` with the other's
  endpoint; `FAILED 0xE5 <reason 1><hash 16>` moves the request to the next path (Lugdunum),
  like a timeout.
- Only frames from the server's IP, on its NAT port or main UDP port, are read.
- **Same server only.** We use `PR_NAT` only for a peer logged in to our own server, and we
  register (or get woken) only there. The cross-server sweep (`SYNC2` to other servers with UDP
  flag `0x40000`, `ST_NAT_PORT` saved in server.met) was retired on 2026-10-26: a registry
  keyed by user hash let anyone locate a known user without being in a transfer with them
  (ed2k-server#40). Peers on other servers go through the foreign callback. `ST_NAT_PORT`
  from older builds' server.met is dropped on load.
- `SYNC2` goes to the family whose `REGISTER` was acked. An IPv6-connected session has no
  IPv4 on eNode-go, so an IPv4 `REGISTER` there falls under the "no takeover from another IP"
  rule and is accepted. LowID sources from that session carry no server IPv4; they still
  count as "on our server" (as for `OP_CALLBACKREQUEST`).
- We match the peer on the punched path by source IP and the user hash in the handoff, not
  by `connAck`; a `SYNC` is tied to its attempt by the peer hash.

### Foreign callback (`0x100000`)

Agreed in andrey23127/ed2k-server#40. A requester asks the target's **own** server, where the
requester is not logged in. It knows that server and the target's LowID from source exchange,
a server's source answer or a saved source list; it names nothing else, so the server hands an
endpoint only to someone who already knows `server + LowID`, as on one server today.

- **Server flag.** UDP status flag `0x100000` (from `OP_GLOBSERVSTATRES` +24), the same
  number as the extension's TCP bit: "the extension, including requests from clients logged
  in elsewhere". The server sends it in every status reply, server probes included. It takes
  an `0xA6` from a client that is not logged in to it. `ST_UDPFLAGS` keeps the word in
  server.met. Without it this path does not serve the peer: no sweep, no other server is
  tried. The peer is then left to the same-server paths and the Kad buddy.
- **Requester → server.** `0xE3 0xA6 <target id 4><0 4><crypt 1><hash 16>`, obfuscated with
  the UDP key that server gave our IP in a status ping, to its UDP obfuscation port, from the
  client UDP socket. The key is valid only for the address that received it, so it proves our
  source address. `crypt` is our `CONNECT_OPT_CRYPT_*` bits, `hash` our user hash
  (eNode-go#4, also ed2k-server#68, JEmuleServer#154). Servers read what they know and ignore
  the rest: 8 bytes, 9, or all 25. Never plain. Re-sent every 5 s, 3 times. A missing key
  on a listed server asks for a stat ping first.
- **Server → target.** TCP `0x37 <requester ip 4><udp port 2><0 4><crypt 1>[<hash 16>]`:
  requester ID 0. A server with eNode-go#4 appends the requester's hash, with `0x80` set, for
  a target with `0x100000` when the request carried one and both support the crypt layer and
  one asks for it (the one-server rule); otherwise no hash. Only to a target whose login
  carried `0x1000 | 0x100000` (it answers with the `0x9F` burst), so Lugdunum-only clients
  (NeoMule, NeoLoader) are never woken for this. ed2k-server also wakes those; they dial as
  on Lugdunum and the requester gets no `0xA7`. With our `crypt` byte the server applies the
  one-server crypt rule and puts the result in the `0x37`; without it, crypt 0 (counted as
  no crypt layer). Since 0.9.87 that rule is refused only when one side requires the crypt
  layer and the other has none: a client set to "require" on either side uses this path
  too, since the requester dials obfuscated with the hash from the `0xA7`. Our own check
  (`cryptCompatible`) is the same rule. Before 0.9.87, and for Lugdunum-only targets (they
  dial from the `0x37`, with no requester hash), any "require" was refused.
- **Target.** Sends no `0xA6`. Punches the requester's endpoint at once and sends `0x9F`
  (obfuscated with its server's key) at 0, 0.5 and 1 s, so the server learns its fresh port.
  The attempt is keyed by the requester's address (it has no ID); a repeat `0x37` from that
  address joins it. A hash in the `0x37` is the requester's own claim, not checked by
  anyone, so it is kept apart (`PeerInfo::cryptHash`): it keys the punches, handoff and echo
  (the requester decodes them with its own hash), so a target set to "require" can punch at
  all; it never keys the attempt, so a made-up hash cannot join or redirect an attempt for
  that hash's owner. The peer's handoff or hello gives the real hash. Crypt bits 0 mean
  unknown, not "unsupported". **No `0x61` follows a `0x37` with requester ID 0**: the server
  has neither the requester's hash nor its TCP port to put in one. The target punches on
  after its 4 s wait and needs no `0x61` to proceed. A stray one is still matched by the
  requester's address.
- **Who dials.** Over QUIC (IPv4) the requester, i.e. the downloader, dials 1 s after the
  `0xA7`. The target punches and waits to be dialled, with no 6 s fallback dial: it has no
  verified hash to obfuscate with, and the requester drops Initials until its `0xA7` came. The
  requester has the peer's hash (from the `0xA7`) for its first Initial.
- **Repeat `0x37`.** Each repeat `0xA6` brings a new `0x37`; once the last burst is done the
  target bursts `0x9F` again, so the server's next `0xA7` has a fresh port. eNode-go needs
  this: it does not set `0x20000`, so we send it no periodic `0x9F` to fall back on. With IPv6 on both
  sides the target dials TCP/IPv6 as on any path.
- **Server → requester.** On the target's first `0x9F`: UDP `0xA7 <target ip 4><udp port 2>
  <target id 4><crypt 1>[<hash 16>]`, obfuscated with the requester's key, from the server's
  UDP port. 0.9.86+ always appends the hash, with flag `0x80` meaning only "use the crypt
  layer"; we read it by length. No `0x9F`
  within 3 s: the same `0xA7` with the last port the server knows for the target (its recent
  `0xA6` or `0x9F`), or nothing when it knows none. The requester reads it only obfuscated,
  only from that server's IP, and matches it by target ID.
- **No oracle.** An unknown, HighID, gone or incapable target gets the requester no answer.
- **Server limits** (no session to kick, so per source IP): a burst of 10, then 1/s (eNode-go:
  `natTraversal` config); at most 60 different targets per 10 min; per target at most 6
  foreign wake-ups a minute; IP-filtered addresses refused.
- **Then** punch and handoff as for any path: TCP/IPv6 when both have IPv6, else QUIC. So
  IPv4-only pairs work too.

- **Nothing came through.** The answer says where the target is, not that the punch works. No
  handoff from it until the attempt times out: the next path that can serve the peer is tried
  (Kad buddy, direct UDP), and only then is the source given up. On other paths an answered
  attempt ends there.

#### Over IPv6 (ed2k-server#70)

Two NATs that map a port per destination (carrier NAT) defeat the IPv4 punch; over native IPv6
only firewalls need opening. So a LowID requester that is still not connected asks once more,
over IPv6.

- **Offer.** The server's tagged `0xA3` (`OP_SERVER_DESC_RES`) has its IPv6 (`0xAE`, HASH16) and
  `ST_NATT_IPV6` (`0xA7`, u8) with bit `0x04`. We also need bit `0x02`, as the request goes
  obfuscated. It is the server's own claim: kept apart from its addresses, in memory only
  (`ForeignIPv6`), used only when global and not IP-filtered. A description normally follows a
  stat reply, which can be hours away, so we ask for one when a source needs it, at most every
  10 min per server.
- **Key.** Bound to our /64, so not the IPv4 key: a crypt ping to that IPv6, TCP + 12, with its own
  challenge. The `0x97` (obfuscated with it, never plain) has the key and the obfuscation port.
  Asked for with the first IPv4 `0xA6`, 3 tries 5 s apart, then 10 min pause; renewed after 4.5 h or
  when our /64 changes. Neither the IPv4 key nor the stat data is touched.
- **Request.** 6 s after the first IPv4 `0xA6`, whether that one was answered or not: the same
  25 bytes (the hash is mandatory here) to the server's IPv6. Every 5 s, 3 times, until answered.
  Not when HighID, without a public IPv6, behind a proxy, or once a handoff of the peer came.
- **Server → target.** The 54-byte `0x61`, IPv4 fields 0, role 1, peer ID `0xFFFFFFFF`. Needs a
  fresh IPv6 `0x9F` of the target; an ed2k-server names its IPv6 to its own clients only with
  `ipv6_publish_sources` on, so with it off a target logged in over IPv4 never sends one and the
  request goes unanswered, though the server still offers it. As for a `0x37` with a hash, that hash is only the requester's
  claim: it keys our punches, the attempt is known by the address. We punch and wait to be dialled.
- **Server → requester.** `0xA7`, 45 bytes, sent at once: `<0 4><0 2><target id 4><crypt 1>
  <hash 16><target ipv6 16><udp6 2 LE>`. Taken only from that IPv6, with that key, for a target we
  asked for; dropped when the hash is not the source's. We then punch both families for another
  20 s, and QUIC dials again, now over IPv6.
- Listed servers only: an unlisted one gets its single ping and no description request.

#### Servers outside our list

A source names its server; it need not be in our list. Pref `natDialUnlistedServers`
(Options → Server, "Always use a source's server for NAT callback", default **on**):

- **On.** An unlisted server is confirmed first by one obfuscated status ping, as eMule sends
  to listed servers: a raw random 4-byte challenge plus 0-15 random bytes to TCP port + 12.
  Only a reply encrypted with that challenge and echoing it counts. It carries the UDP flags, our UDP key and the obfuscation port.
  The server is kept in a small cache (64 entries, dropped after 1 h idle), never added to the
  list, saved or shown.
- **Off.** Only servers already in our list (got3nks' rule in #40).

A peer can name any address, so a bad one could aim pings at a victim. Limits:
- one ping per address per session, answered or not;
- at most 10 such pings per 10 minutes;
- only for a source of an active download;
- the address must pass the server IP rules (LAN only with `filterLANIPs` off) and the IP
  filter, and is never our own address;
- no answer within 15 s, or no `0x100000`, marks the address unusable for the session.

So each client sends a victim at most one datagram of 4-19 bytes per session.

### Kad serving buddy

The compatibility target's dialect, adopted unchanged (`natt-transports-emuleai.local.md` §9.6).

- Requester: 6 `OP_HOLEPUNCH` to the source's Kad endpoint (when known), then
  `OP_REASKCALLBACKUDP` to its serving buddy, plain:
  `<buddy id 16><zero 16><0xA0><our hash 16><opts | 0x20 [| 0x40 while QUIC runs]><file hash 16><our ip 4><udp port 2><hint 1>[<block>]`
  Always the full 73 bytes, then the block; IP and port are zeros when we don't know our public
  IPv4 (was 66 bytes until 2026-11-27). Hint is 2 (QUIC) while the QUIC transport runs, else 0.
- Extension block (emule-qt#265, proposed to eMuleAI in eMuleAI#172, aMule buddies carry it
  since amule-org/amule#2649):
  `<type 1><len 1><value len>` repeated to the end of the body. Unknown type: skip by length.
  An element running past the end, or a lone byte at the end, voids the whole block. It
  follows the hint byte, so eMuleAI (reads up to the hint) and older eMule Qt targets (read up
  to the endpoint) ignore it.

  | Type | Value | Meaning |
  | --- | --- | --- |
  | `0x01` | `<ipv6 16><udp port 2>` (port LE) | requester's IPv6 UDP endpoint, in the `0xA0`. Sent while we have a confident public IPv6 and no proxy; port is the bound UDP port (ToDo: NAT66-mapped port). A longer value is read for its first 18 bytes |
  | `0x02` | as `0x01` | served node's IPv6 UDP endpoint: after the 35 bytes of its refresh, then after the 56 bytes of the hint |
  | `0x03` | empty | in the `0xA0`, always: this requester reads a block after a hint |

  One table for all three places (envelope, refresh, hint). Type values are proposed in
  eMuleAI#172 as the shared one; new types go there first, mentioning aMule.
- Readers: both eMule Qt and aMule take the first `0x01` / `0x02` with a good global IPv6 and a
  nonzero port, reading the first 18 bytes of a longer value.
- aMule as buddy (`aee354c0d`): rewrites the checked `0x01`, keeps `0x03` to itself, passes
  unknown types on unchanged (block up to 256 bytes; since amule-org/amule#2936). eMule Qt as
  buddy forwards the block verbatim; the target checks it.
- [IPv6 punch from both sides](#ipv6-punch-from-both-sides): `0x02` and `0x03`.
- Buddy (we serve one): the existing relay forwards it as a stock `OP_REASKCALLBACKTCP`. When
  the envelope has the zero hash, `0xA0` and option `0x20`, we also send the requester
  `OP_NATT_ENDPOINT_HINT` (`0xAA`, 56 bytes:
  `<ver 1><target hash 16><buddy id 16><file hash 16><ip 4><port 2><opts 1>`) and one
  `OP_HOLEPUNCH`. Endpoint = served client's outside UDP endpoint (below); its Kad port
  only while none is known.
- Served client's UDP endpoint (emule-qt#281, shared with aMule). Measured behind a home
  router and a mobile carrier: one outside port for every destination, kept across 150 s
  idle, inside port *not* kept. So the hello's Kad port is wrong there; the source of the
  served node's UDP packets is right.
  - Buddy keeps per client (never per IP) the source of the latest Kad packet from the
    served node: the `0x51` (`KADEMLIA_FINDBUDDY_REQ`) it accepted, then each refresh. The
    hello no longer overwrites it (`UpDownClient::servedUdpPort`).
  - Refresh = the served node repeats its `0x51` (buddy ID, user hash, TCP port, opts; then
    the extension block, if any) from the client UDP socket, obfuscated to the buddy's Kad ID with the buddy's
    receiver key. No new opcode.
  - Buddy takes a repeat as refresh only with a valid receiver key (proves the IP), the same
    user hash, and the IP of the first `0x51` (TCP IP for a client that claimed over TCP).
    Then it updates the port, answers nothing (no `0x52`), and checks no slot or firewall
    rule. Anything else goes the normal claim path; a buddy that does not know refreshes
    refuses it there ("already a known client" / own buddy), harmless.
  - When: with every `OP_BUDDYPING` (first one at link start, then 10 min), and on demand
    when our buddy relays a `0xA0` to us. Either one only ≥ 45 s (ms clock) after the last
    `0x51` to that IP, the one that found the buddy included: the buddy's flood check allows
    one `0x51` per 30 s per IP and charges dropped ones too, so a 30 s cadence under frequent
    relays drains it to a ban. No 60 s keepalive: the mappings measured outlived 150 s idle,
    and the on-demand refresh covers a moved one.
  - Buddy does not hold the hint for the refresh: it sends `0xAA` at once with the port it
    has. A refresh that moves the port or changes the block within 3 s of a hint sends one more `0xAA` (same
    target, buddy ID, file) with both. The requester treats it like the first one:
    one more endpoint to punch, the freshest.
  - Receiver key: the sender key of the buddy's `0x5A` (`KADEMLIA_FINDBUDDY_RES`), else the
    routing table contact's. Sent with key 0 the buddy takes it as a new request and refuses.
  - No Kad ID or receiver key for the buddy (not in the routing table or buddy store): no
    refresh sent; the hint falls back to the first `0x51` source.
- Target: `processReaskCallbackTCP` sees the zero file hash, reads the embedded opcode and
  starts a target attempt at the endpoint the buddy saw. The self-reported tail is used only
  when that endpoint is not a good public address.
- Target with an IPv6 of its own and a `0x01` element: also punches the requester's IPv6
  endpoint, sends the `0x11` handoff there and arms QUIC on it, so QUIC goes first on IPv6
  (§ Punch and IPv6 handoff). Works when the IPv4 punch never opens (symmetric NAT on both
  sides). With no usable IPv4 endpoint, the IPv6 one alone starts the attempt.
- Requester that sent `0x01`: takes a `0x11` handoff from an IPv6 address it never saw when
  the hash names its target, and keeps that source as the peer's IPv6 UDP endpoint. A stateful
  IPv6 firewall on the requester side drops it until the requester has punched, see
  [below](#ipv6-punch-from-both-sides).
- The requester accepts a hint only from the source's buddy endpoint, naming the buddy ID it
  sent to. The target's punch from the target's IP also gives the endpoint.
- Buddy that does not relay a `0xA0` (no served node with that buddy ID, relay budget spent):
  [failure frame](#failure-frame) reason 3 or 2. A stock reask gets nothing, as before.
- Target that cannot serve a `0xA0`: no shared data path (QUIC on both sides, i.e. `0x40` in
  the opts or tail hint 2; or the `0x01` block plus an IPv6 of our own for the handoff) → reason
  1; a notice limit (32 attempts, 1 per IP per 5 s, 30 min after a failed one) → reason 2.
- A firewalled source with a confident IPv6 publishes it next to its buddy, and the
  downloader dials it first. When that dial fails (the source's v6 inbound is firewalled),
  `UpDownClient::disconnected` drops the v6 route and re-asks the source the LowID way, which
  is this path. Without it the source died on the failed dial.

- Fixed 2026-10-26: a type 3/5 source now keeps its own IP (`FT_SOURCEIP`) as connect address,
  as eMuleAI does. MFC sets none (`srchybrid/DownloadQueue.cpp:1571`, its comment says it should).
  Without it the 6 punches above were never sent and replies could not be matched by address.

#### IPv6 punch from both sides

emule-qt#347, same as aMule since amule-org/amule#2989. Without it the requester never learns
the source's IPv6 endpoint, so its own stateful IPv6 firewall drops the source's punches and
handoffs. Needed when IPv4 does not connect (NAT that maps a port per destination on both
sides, IPv4 blocked). All three nodes must know it; any older one = behaviour as before.

- Source: `0x02` after the refresh to its own buddy only. The nodes a buddy search or the
  remembered-buddy list asks get none.
- Buddy: keeps the block of the latest refresh per served client: a checked `0x02` first, then
  unknown types as received. Malformed: nothing; over 128 bytes: only the `0x02` (a hint goes
  over UDP to an address nobody verified). A refresh without a block clears it.
- Hint: the block follows the 56 bytes only for a requester that sent `0x03`; the `0x02` only
  for one that also named its own IPv6 (`0x01`). Everyone else gets 56 bytes.
- Requester: punches the hinted endpoint at once, then with its other punches (1 s). At most 2
  hinted endpoints per attempt, only when it sent `0x01`, none once a handoff came.
- A hinted endpoint is only punched: no QUIC, no handoff there, `Attempt::peerUdp6` stays
  empty. A dead one must not take the QUIC dial from a working IPv4 path, nor shut out a
  handoff from another IPv6 source (privacy address). The source's `0x11` over IPv6 sets it.
- When that handoff comes after the QUIC dial already went to IPv4, IPv6 gets a dial of its
  own. An aMule source never dials, so nothing else would connect the two.
- Source: the first punch from the requester's IPv6 endpoint gets a handoff at once, once per
  attempt; the 2 s repeats go on.
- Proxy on: our IPv6 is named nowhere (no `0x01`, no `0x02`, the `0x11` handoff goes without
  address), no NAT-T UDP goes to an IPv6 address, no IPv6 `PR_NAT` registration: our UDP does not
  go through the proxy and would show the address it hides. IPv4 as before.
- Proxy with IPv6: the peer's IPv6 from its `0x11` is dialled by TCP through the proxy, at once
  and whatever our role (the peer has no address of ours to dial). "With IPv6" = the proxy
  carried a connection to a public IPv6 address before in this run (`proxyReachesIPv6()`).
  ToDo: SOCKS5 UDP ASSOCIATE, then the UDP side could use such a proxy too.
- The buddy has the block only from a refresh, so not in the first 45 s after the `0x51` that
  found it (refresh gap above). A rendezvous in that window goes the old way.
- Test: `docker/kad/kadnet.py --nat-test-v6`. 2026-12-22: 25 MiB with IPv4 blocked and IPv6
  firewalled on both sides; the same rig with the daemon before this change timed out.

### Direct UDP (Kad type 6 + `nat`)

No introducer: the source is firewalled on TCP, but its UDP is open and verified, so it
publishes Kad type 6 (MFC). A firewalled downloader drops stock type 6 records (MFC
`DownloadQueue.cpp:1586`): the stock direct callback makes the source dial *our* TCP.

- Kad tag `nat` (string name, uint8): `0x01` = QUIC NAT-T. Published on every firewalled
  record (types 3, 5, 6) while the QUIC transport runs; never on 1/4. Storing nodes keep
  unknown string tags, like `ip6`. On 3/5 it is only a hint; the buddy path ignores it.
- The record's connect options (`TAG_ENCRYPTION`) say the same: `0x40` (`CONNECT_OPT_NATT_QUIC`).
  eMuleAI sets only that bit and no `nat`; aMule reads/sets it too. Receiver takes a source
  as QUIC capable on `0x40` **or** `nat` `0x01` (types 3, 5, 6).
- Downloader, firewalled, type 6 with QUIC bit: keeps the source. It sends
  `OP_DIRECTCALLBACKREQ` (`<tcp port 2><our hash 16><opts 1>`, opts = crypt bits | `0x40`) to
  the source's Kad endpoint, obfuscated when the source supports crypt, up to 3 times 2 s apart
  until it dials. The endpoint is known at once: punch, CAPS and the QUIC dial follow as for
  every path.
- Source: `OP_DIRECTCALLBACKREQ` with `0x40` while QUIC runs here and we are firewalled
  starts a target attempt at the sender's endpoint (QUIC armed). No TCP dial-back. Without
  `0x40` the stock handling is unchanged. The stock rate limit (one per IP per 3 min) still applies.
  A `0x40` request past the stock limit that our global direct-callback budget or a notice
  limit holds back gets [failure frame](#failure-frame) reason 2.

## Source exchange

- 2026-10-26: to a requester with `CT_MOD_MISCOPTIONS` bit 4 (QUIC) we also send LowID sources
  that have an IPv4 server. All of them, not only NAT-capable ones (eMuleAI sends only those):
  a HighID receiver can still use a same-server callback. MFC sends no LowIDs
  (`srchybrid/KnownFile.cpp:1068`).
- Wire ID: the raw LowID in the classic records (every version); `htonl(LowID)` on ExtSX,
  as eMuleAI writes it. The server goes in the classic fields or the ExtSX
  `CT_EMULE_SERVERIP`/`CT_EMULE_SERVERTCP` tags.
- Reader fix: LowID is decided by the hybrid form. The ExtSX and classic v3+ LowID records
  were read as a `0.x.x.x` HighID and dropped, eMuleAI's included.
- A received LowID is kept while we are firewalled when a path can serve it, mostly the
  foreign callback (the record names its server).
- 2026-11-12: ExtSX also carries LowIDs we met (address + UDP ports) and LowIDs with a buddy
  (buddy IP/port/ID), plus a buddy offer to a LowID requester. See `extxs-buddy-route.md`.

## Punch and IPv6 handoff

Once an attempt knows the peer's UDP endpoint:

- `0xC5 0xA1` (`OP_HOLEPUNCH`, empty) every second for 20 s. A punch from the peer's IP on
  another port moves the endpoint there (the datagram source wins).
- The handoff, `OP_UDPRESERVEDPROT2` (`0xB2`) frame type `0x11`, every 2 s until the peer's
  arrives, then once as an answer. Sent to the peer's IPv6 UDP endpoint too when one is known
  (`PR_NAT` `SYNC_IPV6`, Kad block `0x01`):

```
<version 1 = 1><flags 1><client id 4><user hash 16><connect options 1><tcp port 2>[<ipv6 16>]
flags: 0x01 IPv6 present, 0x02 answer (do not reply), 0x04 caps: connect options carry our
NAT-T bits (0x40 = QUIC transport runs)
```

- Without `0x04` (eMule Qt before 2026-12-07) the connect options are crypt bits only, and a
  missing `0x40` says nothing.
- With `0x04` and no `0x40`, and no IPv6 on one side: no shared transport, the attempt fails at
  the handoff, not at the 45 s timeout. With IPv6 on both: TCP/IPv6 only, no QUIC dial.

- Sent obfuscated with the client key of the peer's hash when we know it, else plain.
- Accepted only for a running attempt, from the peer's IP, with a matching hash when known.
  The address must be a good, unfiltered, unbanned global IPv6.
- The target dials as soon as it has the peer's address; the requester dials only if no
  connection is up 5 s later. The connection is a normal eD2K TCP connection and attaches to
  the waiting source by its hello.
- That TCP/IPv6 dial is an unpunched inbound connect, which stateful IPv6 router firewalls
  drop. With QUIC, the requester dials QUIC over the punched UDP path when nothing connected
  7 s after the TCP decision (the target 12 s), see
  [natt-quic.md § Who dials](natt-quic.md#who-dials). A QUIC link drops a still pending TCP
  connect; one that comes after TCP connected is closed.
- A punched IPv6 UDP endpoint from the introducer (`PR_NAT` `SYNC_IPV6`) turns the order
  round: QUIC first on that endpoint (requester 1 s, target 6 s), TCP/IPv6 on both sides only
  when nothing connected 5 s later.
- No IPv6 on one side: the QUIC transport carries the connection
  ([natt-quic.md § Who dials](natt-quic.md#who-dials)). The requester dials QUIC 1 s after the
  endpoint is known (2.5 s with an IPv6 of our own, so that a handoff can win first); the
  target only after 6 s with nothing connected. Without QUIC the attempt fails as before.
- When the endpoint is known (and again when a punch moves it), the hub arms the QUIC
  endpoint for the peer's address and sends a CAPS.
- Peers that never send the `0x11` handoff (eMuleAI) are no longer waited for: QUIC does not
  need it. aMule sends it as the source of a Kad rendezvous whose `0xA0` carries `0x01`.
- `peerEndpointReady(hash, endpoint, role)` is still emitted once per attempt.

`0x11` is not in use by the other `0xB2` frame types (`0x00`-`0x03`, `0xFF`: eMuleAI; `0x04`: aMule).

## Failure frame

`0xB2` frame type `0x04` (`OP_NATT_FRAME_FAILED`), aMule's (amule-org/amule#2762, spec:
aMule `docs/NAT_T_Protocol.md` § Failure frame; reserved on eMuleAI#191, emule-qt#313). Tells a
requester its NAT-T request will not be served, so it stops waiting instead of the 45 s timeout.
Covers peers without the `0x11` handoff (eMuleAI, aMule on most paths), where fail-by-inference can't work.

```
<id 16><reason 1>     id: serving buddy ID in a buddy's frame, else the sender's user hash
reason: 1 no shared NAT-T transport, 2 refused for now (a limit), 3 buddy serves no such node
```

Surplus bytes are read past; shorter, or a zero ID: dropped.

| Sender | When | Reason | ID |
| --- | --- | --- | --- |
| Buddy | `0xA0` names a buddy ID we serve no connected node for | 3 | buddy ID |
| Buddy | relay budget of the served node spent | 2 | buddy ID |
| Served node | no shared data path (§ Kad serving buddy) | 1 | our hash |
| Served node | notice limit holds it back | 2 | our hash |
| Type 6 source | `0x40` request held back by the global budget or a notice limit | 2 | our hash |

No frame for a filtered/banned/bad address, a malformed request, or a repeat joining the
attempt in flight (or a late one within 10 s of its end).

- Sending: obfuscated with the requester's hash when its opts carry crypt-supported (`0x01`),
  else plain (dropped under strict NAT-T obfuscation, like every plain `0xB2`). At most one per
  address every 3 s: a request's source can be forged. 19 bytes, smaller than the request.
- Taking: only for a requester attempt on the Kad buddy or direct UDP path that has no handoff
  from the peer and no connection up (TCP or QUIC). From the buddy endpoint we sent the `0xA0`
  to, naming the buddy ID we sent; or from the target's IP (Kad endpoint or punched endpoint,
  any port), naming its hash. Anything else is dropped, one log line a minute.
- Reason 2 on the Kad buddy path, before the hint/punch: the attempt goes on while requests
  are left (3, 5 s apart): each may pass once the limit window moves. After the last one, or
  on the direct path (the stock limit drops repeats), it ends.
- Ending: like a path failure, the next untried path while no endpoint is known, else failed.
  Reason 1: peer not tried again this session, as after a timeout. Reasons 2, 3 and unknown
  ones: cool-down of 10 min (`kRetryLaterMs`), then `PartFile::process` revives the
  `LowToLowIP` source. A reason-2 attempt that times out later cools down the same way.

### Split TCP/UDP address (ed2k-server#40)

The client UDP key is `MD5(receiver hash ‖ sender IPv4 ‖ magic ‖ random)`. The sender puts in
the public IP it believes in (the server's view of its TCP session), the receiver the
datagram's source. A carrier NAT that maps TCP and UDP to different public IPv4s breaks it:
the peer decodes nothing the split side sends. The other direction works (the peer keys with
the IP the split side sees). Fix: a per-peer key IP, never our public IP, IPv4 only.

- Server value: a 36-byte `0x61` (0.9.88) appends `<own_ip 4><own_udp_port 2>`, our UDP
  endpoint from our last accepted `0x9F` (same encoding as `peer_ip`, port LE). Only after the
  crypt byte, so only on an extension pair; absent without a `0x9F` in the last 10 min. A
  public `own_ip` other than our public IP becomes the key IP toward the peer in that `0x61`,
  set before the first punch; equal clears it.
- Peer echo: `0xC5 0xAB` (`OP_NATT_ADDR_ECHO`, client UDP) `<ip 4><port 2>`, the source of a
  datagram that no key decoded, as the sender saw it. `ip` in `peer_ip`'s byte order, port LE.
  - Sent by the peer that gets such a datagram from the host of a running attempt's punched
    endpoint, inside its 20 s punch window, once per attempt, back to that source.
    Obfuscated only (a fixed-layout plain datagram is an easy DPI signature); without the
    peer's hash (foreign wake without one, before its handoff) nothing is sent.
  - Taken only from the punched host inside the punch window, only a public IPv4. It replaces
    the server value for that peer; a server value doesn't replace an echo younger than 60 s.
    The punch and (if still due) the handoff go out again at once with the new key.
- Key IPs live in the client UDP socket per peer address and expire 1 h after their last use
  (256 at most). They apply to every eD2K client datagram to that address: punch, handoff,
  QUIC NAT-T frames, reasks.
- Secure ident v2 over a QUIC NAT-T stream: a LowID peer signs (`CRYPT_CIP_REMOTECLIENT`) the
  IPv4 it sees us at, i.e. our UDP address. We verify with the key IP toward it, else our
  public IP. Plain TCP keeps the server-derived IP.
- Both sides split: neither can decode the other's echo; only the server value helps.
- Per-flow VPN (each flow a new exit): the server value can be wrong; the echo is exact.

## Limits and failure handling

| Rule | Value |
| --- | --- |
| attempt timeout | 45 s, stretched to 25 s after the endpoint arrived |
| concurrent attempts | 32 |
| new target attempts per peer IP | 1 per 5 s |
| failed requester attempt | peer not tried again this session; the source stays as `LowToLowIP` |
| requester attempt ended by failure frame reason 2/3 | peer tried again after 10 min |
| failure frames sent | 1 per address per 3 s |
| failed target attempt | notices from that peer ignored for 30 min |
| attempt ended (either way) | repeat notices and handoffs from that peer ignored for 10 s (ed2k-server re-sends `0x61` twice over ~3 s) |

## Client flow

- `UpDownClient::tryToConnect`: while we are firewalled (no HighID, Kad not open) and a path
  can serve the source, a LowID source goes to `ConnectingState::NatRendezvous` instead of
  failing. `askForDownload` and `PartFile::process` treat such a source as reachable.
- LowID sources are kept while firewalled when a path could serve them: server sources,
  Kad firewalled sources (types 3/5, and 6 with the QUIC bit) and source exchange.
- Nothing works without a data path: the QUIC transport (OpenSSL ≥ 3.5 build) or a confident
  public IPv6.
- Preference `natTraversal` (default on), Options → Server.

## Advertised

While the QUIC transport runs: `CT_MOD_MISCOPTIONS` bit 4 (`0x10`), connect option `0x40`
(where the callback bit is computed), Kad buddy hint 2 and the `0x40` caps bit. `0x80` (uTP)
is never set. Details: [natt-quic.md § Advertising](natt-quic.md#advertising).

## Live rig

`docker/natt/natnet.py` runs one server (two for `enode-foreign` and `ed2k-foreign6`) and two `emulecored` containers on
a Docker bridge network (`172.30.77.0/24`, `2001:db8:4677::/64`, lab mode). Each node refuses the server's
IPv4 dial-back with iptables, so both are LowIDs; A shares a random file, B downloads it.
The run passes when B's rendezvous used the chosen server, a side dialed the peer's IPv6
(TCP, or QUIC on the `SYNC_IPV6` endpoint with `enode`), and the MD5 matches.
`--fw6` adds a stateful IPv6 firewall on each node, as on a home router: new inbound TCP
and unpunched UDP are dropped. TCP/IPv6 then fails and QUIC must carry the transfer (over
IPv6 with `enode`, the QUIC fallback otherwise).

```bash
cp docker/natt/natnet.env.example docker/natt/natnet.env    # point at your server copies
python3 docker/natt/natnet.py --server lugdunum --build      # first run: build the images
python3 docker/natt/natnet.py --server ed2k-server
python3 docker/natt/natnet.py --server enode --keep          # leave it up; --down later
python3 docker/natt/natnet.py --server enode-foreign         # foreign callback
python3 docker/natt/natnet.py --server enode-foreign --unlisted
python3 docker/natt/natnet.py --server ed2k-foreign6         # foreign callback over IPv6
python3 docker/natt/natnet.py --server enode --fw6           # QUIC over IPv6 through the firewall
python3 docker/natt/natnet.py --server ed2k-server --fw6     # TCP/IPv6 dropped, QUIC fallback
```

`enode-foreign` tests the foreign callback with two eNode-go servers:
- A logs in to server 1. B logs in to server 2; iptables rejects B's TCP to server 1.
- Servers run on IPv4 sessions with `PR_NAT` off, in `198.51.100.0/24` (as
  `enode-lugdunum`): the callback and the `0x9F` burst are IPv4, and the UDP key needs a
  public IPv4.
- B learns A from a saved source list (SLS): B adds the link, stops, gets a `.txtsrc` naming
  A's LowID on server 1, and restarts.
- By default B's `server.met` lists server 1 with its live UDP flags (`0x100000`). With
  `--unlisted` it does not, and B confirms server 1 with one obfuscated status ping first.
- Passes when B used `ForeignCallback` and read server 1's `0xA7`, A was woken with
  requester ID 0, B never logged in to server 1, and the file arrived with a matching MD5.
  `--unlisted` also checks that exactly one ping went to server 1 and it answered.
- One-bridge mode only: `--nat real|symmetric` runs a single server.

`ed2k-foreign6` is the same with two ed2k-servers (0.9.92+) on IPv4 and IPv6. The nodes drop each
other's IPv4 UDP, as if two symmetric NATs were in between, and run the `--fw6` firewall. Passes
when B asked server 1 over IPv6, A was woken with peer ID `0xFFFFFFFF`, and QUIC over IPv6 carried
the file.

- Server binaries and checkouts stay outside the repo; `natnet.env` (git-ignored) names them.
  ed2k-server is built in a `rust` container, eNode-go is cross-built with the host's `go`,
  Lugdunum takes the i686 binary and runs it under qemu-i386.
- `--build` rebuilds the daemon image from this tree (`docker/emuleqt/Dockerfile` plus
  `docker/natt/daemon.Dockerfile`); without it the last image is reused.
- Run dirs, logs and per-node packet captures (`config/capture.pcap`) are in
  `~/.cache/emuleqt-natnet/run` (`NATNET_WORK`), cleared at the next run.
- `--console vc` sends a command to the Lugdunum console (`vc` clients, `g` stats).
- Each run starts a fresh server and fresh `server.met` files: a UDP key kept from an
  earlier eserver instance is dead, and a few logins per IP blacklist an address
  (`blacktime=1` in the rig).

### Real NAT (`--nat real`, `--nat symmetric`)

The default `--nat none` is the one-bridge rig above. `--nat real` tests the QUIC NAT-T
transport through real Linux NATs, with IPv6 off, so the IPv6 handoff cannot carry anything:

| Network | Subnet | Members |
| --- | --- | --- |
| `natpub` | `11.78.0.0/24` | server `.10`, router A `.21`, router B `.22` |
| `lanA` | `10.77.1.0/24` | router A `.254`, node A `.11` |
| `lanB` | `10.77.2.0/24` | router B `.254`, node B `.12` |

- Routers (`docker/natt/router`, alpine): `MASQUERADE` out of the public side; `FORWARD` lets
  LAN→pub out and only `ESTABLISHED,RELATED` back in. Linux conntrack keeps the source port
  and filters by remote address and port: a port-restricted cone. `--nat symmetric` adds
  `--random-fully` (a new port per destination), so the punch must fail.
- Nodes sit on their LAN only, default route via the router's `.254` (docker's `.1` gateway is
  never used), `disable_ipv6=1`, no `publicIPv6Override`. They are LowIDs on their own: the
  router drops the server's dial-back. One server only (`enode2` needs `--nat none`).
- Each node shares its own random file and downloads the other's at the same time.
- `--strict` sets `encryption.natTraversalStrictObfuscation` on both nodes (any mode).
- The routers drop unsolicited input to themselves, as a home router does. Accepted, the
  peer's first punch confirms a conntrack entry on the router, our own mapping towards that
  peer then clashes with it and gets a new port, and the peer punches the wrong one.
- `natpub` is public address space on purpose. A server reports a LowID's own IPv4 in
  `OP_IDCHANGE` only when it is public (ed2k-server sends 0 for RFC 1918), and without it the
  node cannot key UDP obfuscation: every QUIC frame would go out plain. The rig checks that
  each node learnt its router's address at login. The TEST-NET ranges fail `isPublicIP()` too.
- Captures: `run/routerA|B/pub.pcap` (public side) and `lan.pcap`; `rules.txt` has the rules.

`--nat real` passes when: both are LowIDs and learnt their router's address; the rendezvous
ran via the chosen server; one side logged `NAT-T: #<n> QUIC dialing`, both `NAT-T: QUIC connected <ip:port> (out|in)`; both files
arrived with matching MD5s; the router captures show no TCP between `.21` and `.22`; the first
UDP datagram of 1200 bytes or more each way does not start with `0xB2` (the QUIC Initial was
obfuscated). With `--strict`, no datagram between the routers starts with `0xB2` at all.
`--nat symmetric` passes when the QUIC dial was made and failed cleanly (`NAT-T: QUIC to …
failed`, or no link before `--timeout`) with both daemons still running.

```bash
python3 docker/natt/natnet.py --server ed2k-server --nat real
python3 docker/natt/natnet.py --server ed2k-server --nat real --strict
python3 docker/natt/natnet.py --server ed2k-server --nat symmetric --timeout 120
```

Timings on one Apple Silicon host: ed2k-server and eNode-go about 4 s from adding the link
to the verified file; Lugdunum about 20 s, most of it eserver's ~12.5 s TCP `0x37` delay.

Kad buddy: `python3 docker/kad/kadnet.py --nat-test` (20 nodes; `docker/kad/Readme.md`). The
source sits behind a NAT and an IPv6 firewall, so the downloader's direct v6 dial is refused
and it falls back to the source's buddy. About 5.5 s from adding the link to the verified
file, after ~5.5 min waiting for the source's buddy.
