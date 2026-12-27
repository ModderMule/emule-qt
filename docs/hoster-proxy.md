# Hoster proxy (host side)

Spec: `docs/ed3k-spec/extensions/proxy.md` draft 0.3. Contract with packmule: `libs/packmule/docs/proxy.md`.
Premium hoster accounts fetch links for ed3k downloaders, paid in credits per 4 MiB piece. packmule
runs wire, payment, commitments and `PROXY` records; the daemon runs resolver, budget, blob store.

## Code

| File | What |
|---|---|
| `src/ed3k/Ed3kProxy.{h,cpp}` | service: asks (Check ≤ 60 s), fetches (resolver Open at piece offset, sparse `data.part` as `startTail`), ads, `WantBlock` of link ids and seeded roots |
| `src/ed3k/Ed3kProxyStore.{h,cpp}` | encrypted blob store, metadata, LRU, pins, export |
| `src/ed3k/Ed3kProxyBudget.{h,cpp}` | §3 budget per hoster site and local day |
| `src/daemon/Ed3kProxyBridge.{h,cpp}` | IPC |
| `src/gui/panels/Ed3kProxyCacheView.{h,cpp}` | Shared Files › "Proxy cache" |
| `Ed3kHosterJoin::ownAccount / loginFor / hosterSite / setForeignTasks` | account state for the proxy; proxy resolver tasks never reach the join (no puzzles to the user) |

Wired in `DaemonApp` next to the hoster join; `setConfig` from `applyHosterConfig()`, on only while
`hosterDownloadsOn()` (ed3k + hosters). Nothing under `config/ed3k` is made while off.

## Settings

Per hoster account (`ed3k: hoster: accounts: [..] proxy: {on, share, reserve, fallbackCap}`, IPC
fields of `ed3kHosterAccounts` rows `proxy`, `proxyShare`, `proxyReserve`, `proxyFallbackCap`):

| Field | Default | Meaning |
|---|---|---|
| `proxy` | on | offer fetches; effective only while the resolver says premium |
| `proxyShare` | 50 % | of `trafficMax` per day |
| `proxyReserve` | 0 | bytes of `trafficLeft` kept |
| `proxyFallbackCap` | 40 GiB/day | when `trafficMax` unlimited/unknown |

Global (`ed3k: hoster: proxy: {cache, seed, floor, maxSize, partialDays, cacheDir}`):

| IPC key | Default | Meaning |
|---|---|---|
| `ed3kHosterProxyCache` | 50 GiB | store cap; 0 = no cache (blob goes once unpinned) |
| `ed3kHosterProxyCacheSeed` | on | whole blobs seeded under their root |
| `ed3kHosterProxyFloor` | 3,000,000 µ/MiB (3 credits, the minimum) | ad floor |
| `ed3kHosterProxyMaxSize` | 8 GiB | non-resumable cap, 0 = no limit |
| `ed3kHosterProxyCacheDir` | `<first temp dir>/HosterProxy` | blob folder; changed: blobs move over in the background if they fit |
| `ed3kHosterProxyDeny` | empty | names and links never fetched: wildcards by `;` (plain text: contained) → `FILTERED` (§10.2) |
| YAML only `partialDays` | 3 | partial unpinned blobs not fetched or asked for this many days go (store sweep); 0 = kept to the cap; whole blobs always to the cap |

GUI: Options › Hoster › "Proxy for others" tab (cache, folder, seeding, floor, max size) and a
checkable group in the Edit hoster account dialog, both with the §2/§10.3 warning text.

## Store

- blobs: `<cacheDir>/<link id hex>-<size hex>`, no extension, sparse; XOR keystream
  `proxyCipher` with a random 32 B key per blob
- work dirs of fetches: `<cacheDir>/work/<blob name>.<n>/data.part`; a piece copied into the blob is punched
  out of it (`punchFileHole`); emptied at start
- folder change: blobs stay readable where they are (`dir` per blob in the metadata), moved one at a time on a
  worker (rename, else a hole-keeping copy), never one being fetched; a failed one stays for this run
- folder change to another volume: only when all blobs fit (their whole sizes) with 10 GiB left free (`kDiskFloor`);
  else they stay, still served, one Hoster log warning, looked at again every 15 s. Quit or another folder change
  interrupts a copy, the blob stays where it was
- metadata: `Config/ed3k/proxy.json` (owner-only): link, size, key, name, host, url, pieces
  `{i, day, cv, blocks}`, root, checksum, lastUse, pinnedUntil, seed, sold; files without metadata are deleted at load
- budget: `Config/ed3k/proxy-budget.json` (owner-only): sold per site and budget day, last refill seen, resume seen
- buyers over a restart: in `Config/ed3k/upload-slots.dat` with the other slots ("Remember the upload queue"); within 30 min
  called back ~5 s after the start (once the hoster login is checked), link checked anew (packmule `docs/proxy.md`)
- packmule's state for late receipts: `Config/ed3k/proxy-state.dat` (owner-only, after paid pieces, given back at start)
- eviction: least recently used whole blobs at the cap, never fetching; pinned ones (7 days after
  `ProxyPaid`) only for a new ask, after unpinned ones and not used for 10 min (§10.1 MAY;
  `Ed3kProxyStore::stays`); what stays fills the cap → `REFUSED{BUSY}`; a file above the cap →
  `REFUSED{TOO_LARGE}`, checked before any eviction, the cap also in the ad's `max_size`; free disk < 10 GiB → new links (no blob
  of that link id) `REFUSED{BUSY}` (§10.1)
- every fetched link → a Hoster log line (§10.3)

## Ask and fetch (0.3)

- **ads** only while credits are configured with a ledger endpoint (`setCanSell`): without reads no hold is seen, nothing is offered
- link checks before Check (§4 → http-source.md §5): `http(s)`, a host, no user info, every
  resolved address global unicast (IPv4-mapped/NAT64/6to4 by their IPv4; a named network allows
  private) → else `REFUSED{FILTERED}`; host not resolvable → `NO_RESOLVER`. `Ed3kProxy::linkTargetAllowed`
- Check over 60 s → `REFUSED{NO_RESOLVER}`
- the link comes from packmule without user info (§12); the resolver Checks and Opens that
- re-Check (§8): a held blob of another size (pieces held) or another checksum (both known,
  kept in the store) → `proxyPieceFailed(CHANGED)`: packmule ends the entries that hold pieces of it,
  the blob goes (`Ed3kProxy::changedAtHoster`); the new downloader goes on with the new file
- **another size asked** (§4): packmule answers `REFUSED{SIZE}` with the real one; before it every other reason. Nothing is
  reserved, displaced or evicted for such an ask; a claimed size evicts nothing before the Check either (`Ed3kProxyStore::hasRoom`)
- **resumable** (§8): plugin's `isResumeable` for link + login (Check, account check; only when the plugin says it
  itself), and what transfers showed (range answer; a resume that started over from 0 → not resumable for 7 days,
  per site). Seen not to wins; unknown = not resumable (`resumableOf`). Also in the ad; `max_size` in the ad only
  for a hoster that can't resume. A whole blob is always `resumable`
- **§5 limit**: resumable opens are told a byte limit (end of the highest piece asked + 768 KiB for JD's write
  buffer); the sidecar holds the transfer there (`limit` op, connection kept at 1 B/s). Nobody asks for 2 min:
  stopped and parked; the next piece within 10 min goes on from the work file, mid-piece, nothing twice
- **streams**: `streamsAt(site)` less the user's running opens (own samples too) there and the proxy's own; else the piece waits
  (5 min, then `REFUSED{FETCH_FAILED}`).
- **failed fetch** (§5): tried 3 times within 2 min, then `REFUSED{FETCH_FAILED}` with a hint when to come back; a
  non-resumable stream that broke isn't tried again. File gone: `GONE`; traffic used up: `PAUSED`. A seek opens a second transfer of the same blob within that
- **size unknown at Check**: an open held at its first byte tells it (counted in sold), else `BUSY`
- **filters** (§10.2): deny list on the link before Check, on the name after it; a file whose root a followed
  filter list (or the own one) refuses or hides is neither offered nor seeded (`setFilter`). Filter lists name roots, eD2K hashes and authors, no links; so for a
  link never fetched here `Ed3kProxyLinkFilter` asks Kad, beside the Check, for `ALIAS SAME` records of the link id
  and of the hoster's checksum (md5, sha1, sha256): **one** record naming a judged file of that size (or telling no
  size) → `FILTERED`. Lists are opt-in and only mark until set to hide or refuse; without such a list nothing is
  looked up. No answer 5 s after the Check (60 s in all) → fetched; the root is judged again once whole. A false
  record can block a link at proxies following lists (user ruling 2026-11-29)
- **budget day** (§3): no JD plugin tells a refill time. Learnt: trafficLeft back at ≥ 98 % of trafficMax from
  ≤ 90 % between two reads ≤ 1 h apart → new budget day, next ones 24 h apart; else local midnight. Bought
  traffic (`noRefill`) teaches nothing. `resume_at` follows
- **addresses** (§4): `GuardedSockets` (sidecar): every direct HTTP socket of every plugin refuses a non-public
  address at its connect, so the checked address is the connected one, redirects too
- **queued reserve** (§3): another non-resumable link takes its place when `proxyDisplaces` says so (higher
  eligible bid), nothing of it is fetched yet, and sell_today + its reserve covers the new one; the engine ends
  the old entry (`ProxyEnded` → reserve released). Lost with eligibility: the engine, same way
- **promised pieces** (§3): sell_today = min(sell_max − sold, trafficLeft − fetched − reserve) − promised. `fetched`: bytes since
  trafficLeft was read, for buyers or the user's own downloads with that login (`countUser`). Promised: reserves (no longer in
  sold; over a budget day too) and the engine's open dues. What is promised is fetched also at sell_today ≤ 0. `proxyQuota` tells
  the engine sell_today less the reserves per site as bytes arrive (`tellQuota`) and with the ads; `proxyPromised` comes off the ad's quota and what a non-resumable accept may reserve
- resume (§8): a new open for piece k starts 64 KiB before the end of what is held: of k's tail, else of the committed
  piece k−1 (`Ed3kProxy::openFor`). Those 64 KiB are compared with the blob (`readPiece`). Different: the tail goes, piece k−1
  is re-fetched whole and handed to `proxyPiece` again (packmule compares its `cv`; another → `CHANGED`, blob dropped).
  Narrower than §8's text, which re-fetches piece k−1 at every resume: that cost 4 MiB per restart. Not resumable: from 0
- **tails**: a fetch that ends (parked 10 min, a seek, stop) writes the pieces it began (≥ 128 KiB) encrypted into the blob
  (`keepTails`; `tails` in proxy.json), so the next open goes on from there, over a restart too. Counted in the cache's cap and
  size; only kept while the cap has room, nothing is evicted for them; never served or told in `have`
- **cap**: held before every fetched piece, those on their way included (`roomFor`): idle blobs go for it, else `REFUSED{BUSY}`
- **hosters charging whole files** (e.g. all of it at the start, restarts free): learnt per site from the traffic read before and
  after a file's first start, while nothing else is fetched there (`Ed3kProxyBudget::startFile`/`judge`); `wholeFile` in
  proxy-budget.json. Then a file counts whole in `sold` once per budget day (whether such a hoster charges again on another
  day isn't known), its bytes no more; accepted only when it fits whole (`PAUSED`, larger than sell_max: `TOO_LARGE`), promised
  from accept until its first byte (`m_charges`). `proxyQuota` then also has what accepted files still need (`engineQuota`)
- non-resumable (§2, §3, §8): remaining size must fit `sell_today`, else `NOT_RESUMABLE`; reserved at accept,
  held while queued; another reserved → `BUSY` with the estimated end as `resume_at`, unless
  its bid is higher than the queued one's (same link too, §3). Fetched to the end at
  once, pieces handed in in order. Downloader gone: the fetch finishes and the whole blob stays; cut short → partial
  blob dropped, unfetched reserve released

## IPC

| Id | Name | Payload |
|---|---|---|
| 1242 | `GetProxyCache` | `[]` → `{running, cap, used, seed, rows: [{link, size, name, host, have, total, lastUse, pinnedUntil, seed, whole, root, sold, uploaded, users, onDisk, held, fetching, served, error}]}` (`fetching`: a hoster open runs; `served`: a Hoster window row of a node names it); `uploaded`/`users`: file bytes sent and to how many nodes, buyers and those of a seeded whole file, counted from `Ed3kUploads::sent`, kept in proxy.json as a hash per node; keys never leave the daemon |
| 1243 | `ProxyCacheAction` | `[action (1 remove, 2 seed on, 3 seed off, 4 export), link hex, size, folder]` |
| 1167 | `PushProxyCache` | `[{...GetProxyCache...}]`, coalesced 500 ms |

1244-1249 kept free for the proxy. Routed by `Ed3kBridge` (range 1242-1249, before the others).

On Queue list: a waiting buyer whose ledger balance can't pay the hold for a turn at our floor (20 MiB × price ≤ 72 % of
the balance less what it signed) shows "waiting for buyer's credits" after its name (`noCredits` of GetUploads rows, from
`ed3k_queue_row.short_of_credits`; balance read at most every 10 min, only for such rows). Nothing is decided by it.

Web: proxy cache on the Hoster page; REST `/hoster-proxy/cache`.

Hoster window: "Show proxy downloads" right of the status filter row (ext controls, UiState `showHosterProxyCache`,
default off) shows one read-only "Proxy downloads" row (hoster icon); off: no proxy rows at all. In it: links fetched for a
node (`Ed3kProxy::served`, ids from 1 << 40, kept 1 h after the node's stream ends), several of one node in a "Hoster proxy
for <node>" package, and every other blob (ids from 1 << 41, GUI only). `ProxyAsk` names one link, no package: the node is
the only grouping. States: Fetching / Partial, nobody asking / Nothing fetched, nobody asking / Failed: why / Complete,
polled with the 2 s source poll. Idle proxy rows don't count as Paused (nothing to resume); failed ones count as Error.
Why a fetch failed (`Ed3kProxy::fetchError`, `error` in GetProxyCache rows and REST, this run only): `captcha`, `login`,
`quota`, `gone`, `private`, `plugin`, `hoster`; gone once bytes come.

## Tests

`tst_Ed3kProxyStore` (uploads per user, folder move, refill day, punched holes; store, cipher round trip with a stand-in keystream, LRU, pins, cap 0,
export, budget, checksum kept), `tst_Ed3kProxy` (no files without premium; link target
addresses; resume open; re-Check `CHANGED`; fetch limit, parking, seek, stream limit,
non-resumable, size probe, folder change with a fake hoster), `tst_HosterSpeed::limitHoldsTheTransfer` (real sidecar) and `tst_Ed3kProxyCacheView` (rows, menu → `ProxyCacheAction`).

Downloader side: [hoster-proxy-buyer.md](hoster-proxy-buyer.md).
