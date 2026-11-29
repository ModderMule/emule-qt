# Proxy download (hoster proxy, downloader side)

Spec: `docs/ed3k-spec/extensions/proxy.md` §4-§9, §12. Contract with packmule: `libs/packmule/docs/proxy.md`
(Contract 2). Selling side: `docs/hoster-proxy.md`.

A hoster download is fetched by other ed3k users' premium accounts, paid in credits per 4 MiB piece.

## Code

| File | What |
|---|---|
| `src/ed3k/Ed3kProxyPlan.{h,cpp}` | pure: pieces, owners, commitments, samples, disputes, ranking, JSON |
| `src/ed3k/Ed3kProxyBuyer.{h,cpp}` | service: search, streams, prices and caps, proofs, late receipts. Engine behind `Ed3kProxyEngine` (tests) |
| `Ed3kHosterJoin` | `Item::viaProxy` / `unverified`, `setViaProxy`, writes the blocks, checksum, finish |
| `src/core/utils/HosterLinkPrivacy.h` | does a link look like it carries a login or session |
| `src/gui/dialogs/HosterProxyDialog.{h,cpp}` | Proxy Details |
| `DaemonApp` | wallet (Ed3kCredit), bid guard, hold list |

## Rules

- **Money.** Nothing is downloaded unless the user chose it per download (mode 1, default) or set mode 2.
  Highest bid `maxPrice` per MiB, `dayCap` per local day (counted from the receipts signed, pieces in flight
  included), holds (credit.md §5.2) within 72 % of the balance: per proxy the rest of the file, 20 to 256 MiB,
  an even share for each proxy there may be. Credits off / balance unread / too low:
  waits with that reason.
- **Credit ledger out of reach** (no node answers for 60 s, `CreditLedgerReach`): paused (`LedgerDown`, shown as Waiting), no mirror,
  no fallback to the link. Pieces asked still come, then the streams close; the proxies are asked again once a node answers.
  A not resumable turn that runs goes on as far as its hold covers (ending it would lose the file). Other ed3k transfers go on
  without credits.
- **The bid stays on the link id.** Every request is rootless, also for a file known in ed3k, so
  no bid is ever made at ordinary sources of the file. A verified root is told with `proxyRooted`.
  `Ed3kCredit::setOwnBid` keeps the general bid setting off these roots.
- **Hiding**: refused (link and node would be tied together).
- **Link**: user info removed; `share` never set. A link that looks private: the GUI warns, mode 2 skips it.
- **Split** over at most 3 resumable proxies, whole pieces, player position first. Not resumable: one proxy,
  from piece 0. `have` sent to a proxy = pieces from it alone.
- **Samples** (only without a root): 1 per 64 pieces and proxy, at least 1, chosen after the proxy committed the piece. Source:
  - own premium account first (`Ed3kProxyOwn`, join's `OwnFetcher`): premium, traffic ≥ 1 piece beyond `proxyReserve`, plugin
    doesn't say "not resumable", a stream free (own downloads and proxy buyers first). One piece by `Open` at its offset, 10 min,
    in `<work dir>/sample`, never a puzzle or code to the user. 3 failures → off for that file (30 min apart)
  - else a mirror (at most 2 checked, hoster with such an account, same size and checksum, or same name): a difference counts
    only with equal checksums, and no link is published from it
  - else a proxy of another site (/24, /48). Other cv = dispute; own fetch or a third proxy decides
  - own piece differs on the commitment's day or the next → proxy dropped for good, its pieces fetched again; later →
    inconclusive, shown, a proxy sample instead
  - own samples are no independent root: no late receipt, no sharing
- **Cap**: over 4 GiB (setting) only with a second site to compare with, or a root, or once an own sample of
  every proxy with pieces agreed (a proxy may send one piece for that first).
- **Proof** (independent root): the own resolver's Check checksum over the whole file, or an ALIAS SAME
  record of a node that is no proxy of the file + block hashes from a source at another site. Looked for at
  the start, every 30 min while it runs, when whole (90 s) and every 6 h for 7 days after.
  Record and commitments disagree: an own fetch of one such piece tells which is false (§6.4); none possible → record let go.
  Then: late receipts (at most 10 GiB per proxy and day, the pair limit; kept and sent again until taken, 7 days), file shared; the link is published only
  after the own checksum matched, or an own sample from the link itself agrees with the proven root.
- **No proof**: the file goes to incoming but is listed in `Config/ed3k/hoster/unproven.txt`, which
  `SharedFileList`/`Ed3kShared` never share (also what its archive held). By path: a file the user moves
  elsewhere is the user's.
- **PAUSED / BUSY / refusals**: the stream is closed, the proxy asked again at its `resume_at` (30 min, 1 h, 24 h).
  **CHANGED**: pieces thrown away, item Failed; only Retry buys again.
- **Mirrors**: nothing bought yet and no proxy, too expensive, or gone → the next mirror through proxies (not one that
  looks private). The last one stays and retries.
- **Finding proxies**: Kad only (user ruling). A proxy advertises premium per hoster domain there; connected peers are not asked.
- **Stop Using Proxy**: what came through proxies and is not verified is thrown away.

## Kept

- `<key>.hoster.part.met`: `viaProxy`, `proxy` {size, proxies [{node, ep4, ep6, commits, pieces, paid, …}], owners, counted}
- `Config/ed3k/hoster/items.json`: the same for complete, unproven items (+ `unverified`, `proofUntil`, `heldFiles`)
- `Config/ed3k/hoster/proxy-buy.json` (owner-only, made on first need): day, spent, receipts seen,
  proxies (pieces bought, dropped + evidence), late receipts

## Settings (`ed3k: hoster: proxyBuy:`)

| IPC key | Default | |
|---|---|---|
| `ed3kHosterProxyBuy` (mode) | 1 | 0 never, 1 per download, 2 by itself without a premium account |
| `ed3kHosterProxyBuyMaxPrice` | 3,000,000 | µ per MiB, at least 3,000,000 |
| `ed3kHosterProxyBuyDayCap` | 0 | YAML/IPC only; 0 = no limit |
| `ed3kHosterProxyBuyRootlessCap` | 4 GiB | 0 = no limit |
| `ed3kHosterProxyBuySamples` | on | own account first, else other proxies; no effect once a root is known |

GUI: Options › Hoster › Proxy download; Hoster tab menu Proxy Download / Stop Using Proxy /
Proxy Details. IPC: `HosterAction` ops `proxy`, `proxyStop`; `GetHosterProxyBuy` = 1244.

Web: Hoster page buttons and `&id=` details; REST `/hoster/{id}/proxy` (`docs/rest-api.md`). Transfers lists no hoster items, so there is no menu there.

## Tests

`tst_Ed3kProxyBuyer` (planner, service on a fake engine, join), `tst_Ed3kProxyLoopback` (two nodes, fake
hoster, fake ledger RPC: Check, pay, fetch, verify, share, late receipt), `tst_HosterPanel`, `tst_Preferences`.

## ToDo

- pieces of several mirrors' proxies in one file: not combined (another link id has commitments of its own, and only a
  checksum shows the mirrors to be one file; suggestion 26 in the spec's proxy-implementation-notes)
