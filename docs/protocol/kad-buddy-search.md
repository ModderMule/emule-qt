# Kad buddy search: why it rarely succeeds, and what eMuleQt does differently

A firewalled Kad node needs a *buddy*: an open node that relays callback requests to it.
On today's network a buddy is very hard to find. This note records the measurements behind
that statement and the two changes eMuleQt makes to the search.

## How the search works

1. The firewalled node runs a Kad lookup (`SearchType::FindBuddy`) and sends
   `KADEMLIA_FINDBUDDY_REQ` (0x51) to the nodes that answer the lookup. The packet carries
   a BuddyID (`~KadID`), the client hash and the TCP port. We append one more byte, our
   connect options, as eMuleAI does. Stock nodes read 34 bytes and ignore it. eMuleAI
   serves its first buddy to anyone but further ones only when a NAT-T bit is set there.
   We read 34 bytes and ignore it too, so our multi-buddy slots stay first come.
2. A node offers itself with `KADEMLIA_FINDBUDDY_RES` (0x5A) only if all of these hold
   (`KademliaUDPListener.cpp` in stock eMule, `process_KADEMLIA_FINDBUDDY_REQ` here):
   - it is not TCP-firewalled;
   - its UDP firewall test finished and came out open;
   - it has no connected buddy. A node serves one buddy at a time;
   - it does not already know the asking client.
   Otherwise it stays silent. There is no "no" answer.
3. The asker checks that the reply echoes its BuddyID (`echo ^ ~0 == KadID`) and opens a
   TCP connection to the offering node. Stock eMule queues offers and dials one at a time.

Stock eMule always walks to the target `~KadID`, asks about ten nodes there, and repeats
every 20 minutes. The neighbourhood of `~KadID` hardly changes between two searches, so
every retry asks nearly the same nodes.

## Measurements

Both runs: 2026-10-10, live Kad network, a separate eMuleQt test instance on random ports
(firewalled), FindBuddy searches to random targets. Each node counts once.

### Run 1 — offer rate

| | |
|---|---|
| Searches | 60 |
| Distinct nodes asked | 299 (v7: 2, v8: 152, v9: 86, v10: 59) |
| Buddy offers received | 2 (0.7 %) |

The BuddyID was random in this run, so the offers were only counted, not followed up.

### Run 2 — offer rate and firewalled state of the nodes asked

Every node that got a buddy request also got a `KADEMLIA2_HELLO_REQ`. Its answer says
whether the node considers itself firewalled (`TAG_KADMISCOPTIONS`: bit 0 UDP, bit 1 TCP;
a v8+ node omits the tag when both are clear).

| Kad version | asked | answered HELLO | TCP-firewalled | UDP-firewalled | open | offers |
|---|---|---|---|---|---|---|
| v7 | 2 | 2 | 0 | 0 | 2 | 0 |
| v8 | 546 | 539 | 43 | 0 | 496 | 0 |
| v9 | 281 | 277 | 40 | 2 | 235 | 0 |
| v10 | 171 | 169 | 13 | 0 | 156 | 1 |
| **all** | **1,000** | **987** | **96** | **2** | **889** | **1** |

121 searches in 17 minutes, about 8 requests per search (each search was stopped after 8 s).
The one offer came from a node that reported itself open. Whether the TCP connection to it
would have succeeded was not measured.

### Both runs together

| | asked | offers | rate |
|---|---|---|---|
| Run 1 | 299 | 2 | 0.67 % |
| Run 2 | 1,000 | 1 | 0.10 % |
| Total | 1,299 | 3 | 0.23 % |

With three events the true rate is uncertain: roughly 0.05 % to 0.7 % (95 % interval).

## What the numbers show

- **A free buddy slot is rare.** About 1 request in 400 is answered.
- **Being firewalled does not explain the silence.** 889 of the 987 nodes that answered
  (90 %) report themselves open, and 888 of those made no offer.
- **Why an open node stays silent** cannot be read off the wire. Three causes remain:
  1. it already has a buddy;
  2. its UDP firewall test has not produced a verified "open" result. Stock eMule then
     refuses to act as a buddy although it reports "not firewalled" in the HELLO;
  3. the request or the reply was lost, or the client does not implement the buddy role.

  The probe cannot separate 1 from 2. So the statement the data supports is "over 99 % of
  open nodes have no buddy slot to give". "They all have a buddy already" is the likely main
  cause, but it is not proven by these runs.
- **Firewalled nodes are undercounted.** A lookup only reaches nodes that accept unsolicited
  UDP. Nodes that are firewalled on both TCP and UDP — the ones that need a buddy — never
  appear in a walk. Their number, and so the real demand for buddy slots, is unknown.

## Measuring the firewalled share on your own node

The probe above cannot see nodes that are firewalled on TCP and UDP. A different sample
does: every `KADEMLIA2_PUBLISH_SOURCE_REQ` a node stores says how the publisher can be
reached. eMuleQt counts them, for the session and cumulative, under
Statistics → Kademlia → Nodes → "Source Publishes Received":

| Row | Source type | Publisher |
|---|---|---|
| Open | 1, 4 | open |
| Firewalled, with Buddy | 3, 5 with a buddy address | firewalled, found a buddy |
| Firewalled, Direct Callback | 6 | TCP-firewalled, UDP open; needs no buddy |
| Firewalled, without Buddy | 3, 5 without a buddy address | eMuleQt node publishing over IPv6 |

The same method gave 44 % firewalled publishers with a buddy in 2006 (R. Brunner,
["A performance evaluation of the Kad-protocol"](https://pages.di.unipi.it/ricci/A-performance-evaluation-of-the-Kad-protocol.pdf),
Eurecom, 100,000 received sources; type 6 did not exist yet).

How to read the rows:

- They count publishes, not nodes. A node sharing several files near this node's ID counts
  once per file, and again at each republish (every 5 hours).
- A firewalled node with no buddy, no open UDP port and no public IPv6 address publishes
  nothing. It is missing, so the firewalled share is a lower bound.
- Only an open node is sent publishes. On a firewalled node the rows read "n/a".
- Only publishes that were stored count; one with a filtered or banned buddy address does not.

### First sample, October 2026

One open eMuleQt v0.6.4 node, one hour, 276 stored publishes (2026-10-10):

| | [Brunner 2006](https://pages.di.unipi.it/ricci/A-performance-evaluation-of-the-Kad-protocol.pdf) | 2026 sample |
|---|---|---|
| Open | 56 % | 63.0 % (174) |
| Firewalled, with Buddy | 44 % | 29.3 % (81) |
| Firewalled, Direct Callback | did not exist yet | 7.6 % (21) |
| Firewalled, without Buddy | — | 0 % (0) |
| Firewalled, total | 44 % | 36.9 % (102) |

- Compare the totals. A direct-callback node would have needed a buddy in 2006.
- The sample shows no degradation since 2006. It is too small to show an improvement: the
  margin is about ±6 points for 276 independent publishes, and wider here because one node
  can count several times.
- "Without Buddy" is 0 because only eMuleQt nodes publishing over IPv6 send that type.
- The 29 % with a buddy does not contradict the low reply rate of a single buddy search
  above. That rate is per attempt; a node that keeps retrying gets a buddy in the end and
  then holds it for a long time.

A few thousand publishes (a day or two, cumulative scope) bring the margin to about ±2 points.

Code: `process_KADEMLIA2_PUBLISH_SOURCE_REQ` (`KadUDPListener.cpp`), fields `sources*` of
`KadCounters` (`src/core/stats/NetworkCounters.h`). They are also in `GET /api/v1/kad/stats`.

## What this means for a search

Chance that one search gets at least one offer, at 0.23 % per request:

| Requests per search | Chance per search |
|---|---|
| 10 (stock eMule) | 2.3 % |
| 20 (eMuleQt) | 4.5 % |

Expected time to the first offer, if every search reaches fresh nodes:

| Requests | Interval | Expected wait |
|---|---|---|
| 10 | 20 min | about 14 h |
| 20 | 20 min | about 7 h |
| 20 | 10 min | about 3.5 h |

These are rough: the rate could be three times higher or four times lower, and an offer
still has to survive the TCP connect.

The stock search does not reach fresh nodes. It asks the neighbours of `~KadID` again and
again; if none of them has a slot, the wait lasts until one of them loses its buddy or the
neighbourhood changes. That is the case the random target removes.

## What eMuleQt does

1. **First search as in stock eMule**, target `~KadID`.
2. **Every further search walks to a random target** as long as there is no buddy, so each
   one asks different nodes. The BuddyID in the request stays `~KadID`: the responder only
   echoes it, and nobody checks where the lookup went. The counter resets once a buddy is
   connected or the node is no longer firewalled.
3. **Retry every 10 minutes** instead of 20.
4. **Up to 20 requests per search** instead of about 10 (`kSearchFindBuddyRequests`).
5. **Nodes that offered are remembered** across restarts (see below).
6. **A candidate we could not connect to is skipped for 1 hour.** Its offers are ignored and
   it is left out of the remembered nodes we ask (`ClientList::isFailedBuddyCandidate()`).
   Only a failed dial or handshake counts, not a buddy that connected and later went silent,
   and not a dial cut short because Kad stopped.
7. **Every offer is dialled at once.** Stock eMule dials one candidate at a time, so a dead
   one held the next for up to 160 s. By then the offering node may have let its claim go
   (5 min on an eMuleQt node, 2 min on aMule 3.3), and a late dial gave a buddy that relays
   nothing. The first candidate to connect becomes our buddy; the others are let go and their
   links close on the normal idle timeout (`ClientList::requestBuddy()`, `processKadList()`).

8. **Search under "Require obfuscation" when NAT-T can carry the link** (setting on, and
   QUIC NAT-T running or a confident public IPv6 for the handoff). Stock eMule never searches
   then: a stock `OP_CALLBACK` names no user hash, so we can't answer it obfuscated. A
   forwarded NAT-T rendezvous (0xA0) names it, and so does a callback from a requester with
   the crypt fields (see [Obfuscated callbacks](#obfuscated-callbacks)), so the buddy is still of use
   (`Kademlia::maySearchBuddy()`, `NatRendezvous::hasDataPath()`, aMule #2729). An offer from a node our crypt settings or its
   own rule out is ignored before the dial, so it is not marked failed for an hour
   (`UpDownClient::cryptOptionsIncompatible()`).

Code: `Kademlia::buddySearchTarget()` and step 6 of `Kademlia::process()`
(`src/core/kademlia/Kademlia.cpp`), FindBuddy case of `Search::storePacket()`
(`src/core/kademlia/KadSearch.cpp`).

All eight are deliberate departures from stock eMule. The extra load on the network is small:
at most 20 small UDP packets every 10 minutes, and only while the node is firewalled and
without a buddy.

Even so, a buddy remains a matter of hours. A firewalled node with a public IPv6 address
therefore publishes to Kad without a buddy (see `ipv6-spec.md`).

### Remembered buddies

Every restart used to forget which nodes had offered. The first search after a start then
asked the same `~KadID` neighbours that had already refused. Now a node that answers
`KADEMLIA_FINDBUDDY_RES` is stored in `<ConfigDir>/kadbuddies.dat`:

- **Stored:** IP, Kad UDP port, TCP port, user hash, Kad ID (when the routing table knows it),
  connect options, and when it last offered, was asked, and connected. File v2 also keeps
  the last session's firewall verdict (firewalled / open / unknown); v1 files load as unknown.
- **Limit:** 16 nodes; a new offer replaces the oldest one.
- **Asked:** at the start of each buddy search, up to 5 stored nodes get a
  `KADEMLIA_FINDBUDDY_REQ` sent straight to them, most recent buddy first (last link up,
  then last offer). A node is not asked again within 30 minutes.
- **Asked on connect:** if the last session ended firewalled, all stored nodes (up to 5) are
  asked as soon as Kad connects and still needs a buddy, ignoring the 30-minute window,
  instead of waiting for the first buddy search at +5 min. Kad starts out firewalled until
  the TCP check confirms otherwise, so this is the normal start state.
- **Verdict:** open once TCP is confirmed by 2 nodes or UDP is open and verified;
  firewalled once the TCP check finishes without that. A session with no final answer keeps
  the previous verdict.
- **Open later:** when Kad turns open, the buddy link is dropped (`Kad: dropping buddy …
  — we are open`); the node stays stored. The request is the same packet the search sends and is
  out-tracked the same way, so the answer goes through the normal path.
- **Dropped:** after one ask with no offer within 3 minutes, or 14 days after its last offer.

Code: `kad::BuddyStore` (`src/core/kademlia/KadBuddyStore.{h,cpp}`),
`Kademlia::askRememberedBuddies()`, `KademliaUDPListener::sendFindBuddyReq()`.

### Log lines

With Kad logging on, `emulecored_Kad.log` shows the buddy's state:

| Line | Meaning |
|---|---|
| `Kad: dialling buddy candidate …` | an offer is being connected |
| `Kad: buddy set — ip:tcp (UDP p) 'name' version` | we have a buddy |
| `Kad: buddy lost — …, held N s` | it went away |
| `Kad: buddy candidate … failed` | the dial or handshake failed |
| `Kad: not asking … again for 60 min`, `Kad: buddy offer from … ignored — failed within the last hour` | the 1-hour skip |
| `Kad: buddy candidate … released — buddy already set` | a second candidate connected too |
| `Kad: no buddy candidate left` | every dialled candidate failed |
| `Kad: buddy link … closed (reason) after N s` | socket closed; the reason tells who closed it |
| `Kad: BUDDYPING → ip`, `Kad: BUDDYPONG from ip` | the keep-alive, every `buddyPingMinutes` (preferences.yml only, 1-10, default 4; stock 10) |
| `Kad: serving buddy …`, `Kad: stop serving buddy … — reason` | an open node's served buddies |
| `Kad: remembered buddy offer from …`, `Kad: asking N remembered buddies`, `Kad: forgetting buddy …` | `kadbuddies.dat` |
| `Kad: loaded N remembered buddies, last session firewalled`, `Kad: firewalled last session — asking remembered buddies on connect` | ask on connect |
| `Kad: dropping buddy … — we are open (TCP\|UDP verified)` | no buddy needed any more |

### Keep-alive timing

As in stock eMule (`BaseClient.cpp:166`), a new client sends its first `OP_BUDDYPING` 10
minutes after it is created, and accepts one only 13 minutes after. Before this was fixed,
eMuleQt pinged as soon as the buddy connected, and a stock buddy ignored that ping. The
link survives without the ping either way: a buddy socket times out after 40 s + 15 min.

## Obfuscated callbacks

Agreed with aMule in [#2922](https://github.com/amule-org/amule/issues/2922), aMule side in
[#2952](https://github.com/amule-org/amule/pull/2952) and its `docs/NAT_T_Protocol.md`. A stock
callback carries the requester's address, not its user hash, so the target can only dial it
plain, and a peer that requires obfuscation can't use the callback at all. The requester now
sends its crypt options and user hash too:

```
Requester -> Buddy   KADEMLIA_CALLBACK_REQ 0x52 (UDP): <BuddyID 16><FileHash 16><TCPPort 2><zero 4><CryptOptions 1><UserHash 16><tail>
Buddy -> Target      OP_CALLBACK 0x99 (TCP):           <BuddyID 16><FileHash 16><RequesterIP 4><TCPPort 2><CryptOptions 1><UserHash 16><tail>
Requester -> Buddy   OP_REASKCALLBACKUDP 0x94 (UDP):   <BuddyID 16><zero 16><0xAD><UserHash 16><CryptOptions 1><FileHash 16><zero 4><TCPPort 2><tail>
Buddy -> Target      OP_REASKCALLBACKTCP 0x9A (TCP):   <RequesterIP 4><UDPPort 2><zero 16><0xAD><UserHash 16>...<tail>
```

- **Fields.** Raw MD4 user hash; the crypt bits `OP_CALLBACKREQUESTED` carries. The zero slot is
  eMuleAI's IP hint, written zero and skipped. In the `0xAD` message it falls on bytes 66-71, which
  eMuleAI's buddy reads as an IP + port and ignores with a zero IP. Port little-endian.
- **Tail.** `<type 1><len 1><value>` elements, at most 256 bytes. None defined; none sent.
- **Buddy.** Sets bit 12 of `CT_MOD_MISCOPTIONS` (`MODMISC_KADCALLBACK_CRYPT`) in every hello.
  From a 0x52 of 55+ bytes it builds the 55-byte 0x99 and copies the tail unread; a tail over
  256 bytes is dropped, the fields kept. A shorter 0x52 gives the stock 38 bytes. The relay
  budget counts the real size. The `0xAD` goes on as any reask (stock, eMuleAI and we forward
  the body as read).
- **Requester.** Always sends the 55-byte 0x52 to a buddy whose address it knows. The
  `FindSource` search for an unknown buddy address still sends 34 bytes: most of the 20 nodes
  asked are not the buddy. When we or the target (by its Kad record) require obfuscation, the
  `0xAD` goes first, over IPv4: a legacy buddy drops the fields from the 0x52, and the target
  matches the two by the IPv4 + TCP port its buddy saw. A target without the extension answers
  the `0xAD` with `OP_FILENOTFOUND`; one from the target's IPv4 within 30 s keeps the source.
- **Target.** Fields in the 0x99, or from a `0xAD` of the last 10 s: dial with that hash and those
  options. A hash other than the one we know for that client clears its crypt flags, as for a
  server callback (`UpDownClient::applyCallbackCrypt()`). Without fields: a dial as before (plain, or
  with the hash of a client we already know there and may dial), and once more with the hash if a
  `0xAD` comes within 10 s and the first did not connect. If we require obfuscation and know no
  such client: wait up to 3 s for the `0xAD`, else no dial. Behind a buddy with bit 12 we don't
  wait and ignore the `0xAD`, since that buddy would have relayed the fields. A `0xAD` alone
  dials nothing; one for a file we neither share nor download is dropped.

Code: `kademlia/KadCallbackCrypt.h` (layouts, decision, state),
`KademliaUDPListener::process_KADEMLIA_CALLBACK_REQ()` (buddy),
`UpDownClient::sendKadCallback()` and `sendKadCallbackCrypt()` (requester),
`UpDownClient::processCallbackPacket()` and `processKadCallbackCrypt()` (target), the
`OP_FILENOTFOUND` handler in `CoreSession.cpp`. Tests: `tst_KadCallbackCrypt`,
`tst_ClientList::callbackPacket_cryptFieldsDialWithTheHash`,
`tst_CallbackAndQueueRank::kadCallbackRelay_relaysToBuddy` and
`kadCallback_requiredCryptSendsTheReaskFirst`.

## An open eMuleQt node serves several buddies

The search changes above only help a firewalled node look harder. They do not add buddy
slots. An open eMuleQt node adds slots: it serves up to 128 firewalled nodes instead of one,
8 at the default upload capacity (see [Limits](#limits)).
This is a deliberate departure from stock eMule.

### Why no protocol change is needed

"One buddy per node" is a rule of the serving node's own bookkeeping (`m_pBuddy`,
`m_nBuddyStatus` in `ClientList`). It is not visible on the wire. Every packet a serving
node has to route already names the firewalled node it is meant for:

| Packet | Direction | Selector already in the packet | Stock handling (`srchybrid/`) |
|---|---|---|---|
| `KADEMLIA_FINDBUDDY_REQ` | firewalled → open | BuddyID, client hash | `KademliaUDPListener.cpp:1693` returns when a buddy is connected. Local decision |
| `KADEMLIA_CALLBACK_REQ` | third party → open | BuddyID (first 16 bytes) | `KademliaUDPListener.cpp:1773-1795` reads the ID, does not compare it (`JOHNTODO`), and forwards to the one buddy |
| `OP_REASKCALLBACKUDP` | third party → open | BuddyID (first 16 bytes) | `ClientUDPSocket.cpp:210` compares it with the one buddy's ID |
| `OP_BUDDYPING` / `OP_BUDDYPONG` | firewalled ↔ open, TCP | the TCP connection | `ListenSocket.cpp:1409` accepts it only from the one buddy |
| `OP_CALLBACK`, `OP_REASKCALLBACKTCP` | open → firewalled, TCP | the TCP connection | sent on the buddy's socket |

A node that serves several buddies looks the target up by BuddyID where stock code takes
`m_pBuddy`. Packet formats, opcodes and tags stay as they are.

The serving node learns the BuddyID from `KADEMLIA_FINDBUDDY_REQ` and stores it with the
client (`ClientList.cpp:742-743`). The copy in `KADEMLIA_FINDBUDDY_RES` is only an echo: the
asker uses it to check that the reply answers its own request
(`KademliaUDPListener.cpp:1743-1744`) and identifies the buddy by IP, TCP port and client
hash. The BuddyID is declared by the firewalled node and never verified, so it selects a
served node but does not authenticate it.

The other two parties see no difference:

- **The firewalled node** has one buddy as before. It publishes that buddy's IP and port with
  its own BuddyID (`Search.cpp:664-669`), pings it over TCP, and accepts `OP_CALLBACK` only
  when the ID in it is its own (`ListenSocket.cpp:1377`). It cannot tell how many others the
  buddy serves. So this works for stock firewalled clients too.
- **The calling client** sends the BuddyID it got from the source entry to the buddy's
  address (`BaseClient.cpp:1435-1446`). Unchanged.

Two points differ from stock, both on the serving node only:

- Stock forwards a `KADEMLIA_CALLBACK_REQ` without checking the BuddyID, and the firewalled
  node drops a callback that is not for it. eMuleQt matches the ID and drops a request for a
  node it does not serve.
- Stock allows one `KADEMLIA_CALLBACK_REQ` per minute from one IP
  (`PacketTracking.cpp:144-146`). A fifth request in one burst bans that IP
  (`PacketTracking.cpp:187-192`). With one buddy per node a caller never needs more. With
  several, a caller that wants two nodes behind the same buddy would lose its second request,
  and a caller that wants five would be banned. eMuleQt allows 100 requests per minute for
  each buddy slot (`maxServedBuddies`) from one IP, and relays 100 per minute from one IP to
  each served buddy, more while all served buddies together use under half the combined
  budget. aMule 3.3 relays 1 per minute per IP and buddy.

### How eMuleQt does it

The two buddy roles are kept apart:

- `ClientList::getBuddy()` / `buddyStatus()` is only the buddy this node uses while it is
  firewalled. Unchanged.
- A *served buddy* is a firewalled node this node relays for. The client carries the mark
  (`UpDownClient::isServedBuddy()`), set when the node's `KADEMLIA_FINDBUDDY_REQ` is
  accepted. A served buddy never becomes `getBuddy()`.

| Step | Code | Behaviour |
|---|---|---|
| Offer a slot | `process_KADEMLIA_FINDBUDDY_REQ`, `ClientList::incomingBuddy()` | answers while the connected served buddies are below the limit (`canServeAnotherBuddy()`); a pending claim takes no slot, as in stock code |
| Callback relay | `process_KADEMLIA_CALLBACK_REQ` | picks the served buddy by BuddyID (`findServedBuddy()`) |
| Reask relay | `OP_REASKCALLBACKUDP` handler in `CoreSession.cpp` | same lookup |
| Keep-alive | `UpDownClient::processBuddyPing()` | answers the ping of any served buddy |
| Housekeeping | `ClientList::processKadList()` | see below |

A served buddy is dropped when:

- this node becomes firewalled on TCP and UDP, or Kad loses its contacts (all are dropped);
- the served node is no longer LowID, so it opened its port (as stock does for its one buddy);
- the limit was lowered, or more claimants connected than slots exist: the newest ones go
  first.

### Limits

| | Value | Where |
|---|---|---|
| Served buddies | 0 = auto (default), else 1–128 | preference `maxServedBuddies`, Options → Extended |
| Auto value | by upload capacity, see below | `Preferences::autoServedBuddies()` |
| Served buddies in effect | the preference or its auto value, at most a tenth of `maxConnections` (minimum 1) | `Preferences::servedBuddyLimit()` |
| Pending claim (answered, not yet connected) | reserves nothing, released after 5 minutes | `kIncomingBuddyTimeoutSecs` |
| Served buddies per IP | 1, pending or connected; a second one that connects is released | `ClientList::incomingBuddy()`, `processKadList()` |
| Pending claims in total | 64, a further one releases the oldest | `ClientList::kMaxPendingBuddyClaims` |
| Relayed bytes per served buddy | 64 KiB per minute, both kinds on one budget | `UpDownClient::allowBuddyRelay()`, `kBuddyRelayBytesPerMin` |
| `OP_REASKCALLBACKUDP` size | at most 8,228 bytes, the format maximum (65,535 parts); larger is dropped | `kMaxReaskCallbackUdpSize` |
| `KADEMLIA_CALLBACK_REQ` per caller IP | 100 × the limit in effect per minute (stock: 1) | `PacketTracking::inTrackListIsAllowedPacket()` |
| `KADEMLIA_CALLBACK_REQ` per caller IP and served buddy | 100 per minute; more while the combined budget is under half used | `UpDownClient::callbackSenderUnderLimit()`, `kCallbacksPerSenderPerMin` |
| Combined relay budget | 64 KiB per minute for each slot in effect, filled or not | `ClientList::servedRelayBudget()`, `servedRelayBelowHalf()` |
| Silent link (≥ 15 min, no ping, nothing relayed) | that IP is not served for 30 min | `ClientList::noteSilentServedBuddy()`, `kSilentBuddyCoolOffSecs` |

Each served buddy holds one idle TCP connection, kept open by its ping (every 4 minutes by default from eMule Qt, 10 from others), and
counts against the connection limit. That is why the limit in effect is at most a tenth of
`maxConnections`: at the default of 500 connections the cap is 50 and never binds; at 100
connections at most 10 nodes are served. Lowering `maxConnections` (the scheduler can do
that too) drops the newest served buddies over the new limit.

The callback limit keeps the stock bucket and ban threshold; only the cost of one request
changes. At 8 slots a burst of 800 requests from one IP passes, the 801st is dropped,
and the IP is banned at the 3,201st. The limit for `KADEMLIA_FINDBUDDY_REQ` stays as in stock.

The relay then counts per caller IP and served buddy: 100 a minute, and above that only
while all served buddies together use under half the combined budget (64 KiB a minute for
each slot: 512 KiB at 8 slots, 8 MiB at 128). Each buddy's own 64 KiB still applies. A relayed `OP_CALLBACK` makes the
served node dial the address in the request, and an unkeyed UDP sender address can be
forged, so one IP cannot take a buddy's whole budget. aMule 3.3 relays 1 a minute per IP and
buddy and counted 6 drops by it in 23 h, 3 of them from its own network
([#1809](https://github.com/amule-org/amule/issues/1809)). 1 is too few for many callers
behind one carrier NAT address.

A served node that holds its link for 15 minutes without one `OP_BUDDYPING` and without
anything relayed to it gains nothing from the slot. aMule saw two 2.3.1 nodes re-link about
2 minutes after each 25-minute silence timeout, 46 times in 23 h, holding 6 % of the buddy
time. When such a link ends, its IP is refused for 30 minutes, by Kad request and by TCP claim, and
gets no ExtSX buddy offer. Kad v0 nodes never ping and are exempt.

The budget counts the bytes relayed to the served node, the body of the TCP packet it gets:

| Relayed packet | Bytes | Fit in 64 KiB |
|---|---|---|
| `OP_CALLBACK` from a `KADEMLIA_CALLBACK_REQ` | 38, with crypt fields 55 (+ tail up to 256) | about 1,700 / 1,190 |
| `OP_REASKCALLBACKTCP`, IPv4, 700 MB file | about 45 | about 1,450 |
| same, 4 GiB file | 92 | about 710 |
| same, largest `OP_REASKCALLBACKUDP` (8,228 B) | 8,218 (IPv6 8,234) | 7 |

Bytes, not packets: a packet count high enough for a full eMuleAI queue (20,000 waiting, a
reask every 15 min, about 1,333 a minute) let a flood of large forged reasks take hundreds of
KB/s. The byte budget holds a flood to 1.1 KB/s per served node. A dropped reask is not lost:
the downloader falls back to a callback request. Same budget as aMule 3.3
([#1809](https://github.com/amule-org/amule/issues/1809)).

A relay drops a request over these limits without an answer. The requesting node therefore
counts as well and does not send what would be dropped (`BuddyRelayBudget`, reached through
`ClientList::allowRelayRequest()`):

| | Requester-side rule | Sent from |
|---|---|---|
| `KADEMLIA_CALLBACK_REQ` per relay IP | the relay's bucket: 8 at once, then one per 7.5 s | `UpDownClient::tryToConnect()`, `FindSource` search |
| `KADEMLIA_CALLBACK_REQ` per relay IP and buddy ID | 1 per minute, aMule's relay rule | the two above |
| `KADEMLIA_CALLBACK_REQ` and `OP_REASKCALLBACKUDP` per buddy ID | 64 KiB relayed in any 60 s, a reask charged in its IPv6 form | the two above and `UpDownClient::udpReaskForDownload()` |

- The requester does not know the relay's slot count, so it assumes 8, the auto value at the
  default upload capacity (`kAssumedRelayServedBuddies`).
  A relay set lower still drops some requests; a relay set higher is used below its limit.
- The per-buddy rule is a sliding window. The relay counts in a fixed minute whose start the
  requester cannot see, so only "64 KiB in any minute" is sure to fit into it.
- A held-back callback request leaves the source waiting for the callback, and the attempt
  ends by the usual timeout, as it does when the relay drops the packet. A held-back reask
  is not counted as a sent UDP packet and is tried again on the next pass.
- The stock limit of one callback request per minute and IP is not mirrored. A stock relay
  serves one buddy, so the per-buddy rule covers it. The per-buddy rule mirrors aMule's
  relay, the strictest; an eMuleQt relay allows more, but one caller rarely needs more than
  one callback a minute from one node. ToDo: raise it toward eMuleQt relays only once
  eMuleQt is common. The requester never talks to the relay and the buddy route carries no
  client kind, so the firewalled node would set an "eMuleQt relay" bit in our LowID route
  tags (ExtSX and own hello, `extxs-buddy-route.md`) when its buddy is eMuleQt.

The number of served buddies is kept small on purpose:

- every served node depends on this one node. When it goes offline, all of them are
  unreachable until each finds a new buddy, which takes hours;
- other nodes drop a source whose buddy IP they have banned or filtered
  (`KademliaUDPListener.cpp:1345-1356`, `DownloadQueue.cpp:1560-1565`). One ban of the buddy
  hides every node behind it;
- every slot raises the callback limit above by 100 a minute, so the node accepts more
  unverified UDP requests from one IP before it drops or bans;
- every slot costs a TCP connection and relay traffic.

A node that uses a buddy itself offers no slot.

One served buddy per IP: the TCP connection proves the IP, so this bounds what one host takes
from one node. A subnet rule would refuse neighbours behind one carrier NAT pool, the users
this is for.

`KADEMLIA_FINDBUDDY_REQ` is one unverified UDP packet, so its sender address can be forged.
That is why a claim reserves nothing and the total is bounded by release, not by refusal:
forged requests can neither fill the slots nor lock real nodes out of claiming.

The Network Info dialog shows "Buddies served: n / limit" while the node is open.

### Slot count by upload capacity

The slot count follows the line, as DavidXanatos suggested in the
[forum thread](https://forum.emule-project.net/index.php?showtopic=167269&pid=1111154&st=0&):
a node on a 100 Mbit/s line can serve many buddies at no cost to itself. It is tiered on the
configured upload *capacity* (`maxGraphUploadRate`, Options → Statistics), not on the upload
limit. The limit is a user's choice to share less; it says nothing about how many idle
connections and small relays the line can carry, and USS moves it all the time.

| Upload capacity | Served buddies |
|---|---|
| unknown (0) | 8 |
| below 4 Mbit/s (488 KiB/s) | 4 |
| below 20 Mbit/s (2,441 KiB/s) | 8 |
| below 100 Mbit/s (12,207 KiB/s) | 16 |
| below 500 Mbit/s (61,035 KiB/s) | 32 |
| below 1 Gbit/s (122,070 KiB/s) | 64 |
| 1 Gbit/s and above | 128 |

KiB/s are 1,024 bytes a second, as the first-start wizard converts a line (`mbitToKiB()`).

Capacity 0 (unknown) is only reachable through `preferences.yml`, IPC or REST; the Options
page and the first-start wizard set at least 1 KiB/s. USS reads 0 the same way.

- A served buddy costs one idle connection and at most 64 KiB of relays a minute (about
  1.1 KB/s, 8.7 KB/s at 8 slots), so bandwidth is not what limits it. The tiers keep a slow line's connections for transfers.
- The risks below grow with the tier: every node behind one buddy loses it at once, and
  the callback flood limit grows with the slot count.
- The cap of a tenth of `maxConnections` still applies on top: at the default of 500
  connections no node serves more than 50. The first-start wizard therefore raises the
  connection limit for a fast upload line, never lowers it (`connectionsForLine()`,
  `ConnectionPresets.h`):

  | Upload line | `maxConnections` at least | Buddies it allows |
  |---|---|---|
  | up to 100 Mbit/s | unchanged (default 500) | 50 |
  | above 100 Mbit/s | 1,000 | 100 |
  | 1 Gbit/s and above | 1,500 | 150 |

  A capacity typed into Options leaves the connection limit alone.
- A set value (1–128) overrides the tiers. Existing profiles keep their set value; only new
  ones start at auto.

Suggested for other clients: the same tiers, or a fixed count no higher than the client's
connection budget allows. aMule 3.3 plans 4–16 (default 8, advanced setting), a third of them
kept for NAT-T nodes, and tests both NAT-T bits of the connect options byte, `0x40` (QUIC)
and `0x80` (uTP) ([#1809](https://github.com/amule-org/amule/issues/1809)). eMuleAI tests
only `0x80`, so QUIC-only nodes, eMuleQt among them, never get its extra slots.

### How much it helps

- It adds slots only on nodes that run eMuleQt. Stock nodes keep one slot. The effect on
  the network grows with the share of open nodes that run eMuleQt.
- It does not help a firewalled eMuleQt node directly. That node gains only when some open
  node elsewhere offers more slots.
- Each open eMuleQt node serves 8 firewalled nodes of any client instead of one (at the
  default capacity; 4 to 128 by line). The
  firewalled node and the calling client need no change, so stock clients gain as well.
- The gain grows in a straight line with deployment. If a share *p* of the open nodes runs
  eMuleQt, the number of slots rises by the factor 1 + 7*p*: 7 % more at a share of 1 %,
  35 % more at 5 %. A taken slot stays taken, so new slots fill once.
- Only a node that is firewalled on TCP and UDP needs a buddy. A node with open UDP uses
  direct callback and never searches for one (`ClientList.cpp:594`, `Search.cpp:647-661`).
- A buddy does not connect two firewalled nodes. A firewalled caller discards such a source
  (`DownloadQueue.cpp:1556`).
- If the silent open nodes in the probe are silent because their UDP test is unverified
  (cause 2 above) and not because their slot is taken, more slots on stock nodes would not
  have changed the result. The change rests on cause 1 being the main one, which the probe
  makes likely but does not prove.

Tests: `tst_ClientList` (`servedBuddies_*`), `tst_CallbackAndQueueRank`
(`kadCallbackRelay_relaysToBuddy`). Not yet observed on the live network.
