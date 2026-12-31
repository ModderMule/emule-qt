# BitTorrent module (`src/bt`, eMule::Bt)

Torrent downloads through libtorrent-rasterbar 2.1, in the daemon. Design and phases:
`docs/BitTorrentModule-Research.local.md`. Joining torrents with ed3k under BLAKE3
(`docs/ed3k-spec/extensions/torrent.md` §4): `libs/packmule/docs/torrent-join.md`.

## Layout

| File | What |
|---|---|
| `src/bt/BtSession.{h,cpp}` | façade the daemon owns: libtorrent session, alert drain on the Qt thread, resume data and session state, seed limits |
| `src/bt/BtTypes.h`, `BtIds.{h,cpp}` | plain Qt rows, settings, outcomes, IP ranges; the id `bt:v1:<40 hex>` / `bt:v2:<64 hex>` |
| `src/bt/BtJoin.h` | what an ed3k join sees: `BtLayout` (pieces, files), `BtJoinSink` (piece checks) |
| `src/bt/session/BtSettingsMap.*` | BtSettings → `settings_pack` (UPnP/NAT-PMP off) |
| `src/bt/session/BtJoinDiskIo.*` | `disk_interface` around `pread_disk_io`: the door an ed3k join uses to veto pieces |
| `src/bt/add/BtAddSource.*` | `.torrent` bytes / magnet → `add_torrent_params` |
| `src/bt/torrent/BtTorrentView.*` | `torrent_status`, files, peers, trackers → rows |
| `src/daemon/BtBridge.*` | IPC 800-899 and the CBOR rows; 503 when the module is not built or off; the IP filter handed over |
| `src/ed3k/Ed3kTorrentJoin.*` | the ed3k join of torrents (Part C), see "ed3k join" below and `docs/ed3k-module.md` |

Only `BtSession.h`, `BtTypes.h`, `BtJoin.h` and `BtIds.h` are free of libtorrent types.

## Daemon

- `DaemonApp` constructs `BtSession` always; `btEnabled()` (default on) gates the start. Options
  save → `IpcServer::btConfigChanged` → `applyBtConfig()` starts, stops or applies settings. Off,
  the session stops: nothing downloads or seeds and the port closes; torrents stay in the list
  (resume data) and continue when it is switched on. Prefs migration v3 switches it on once,
  because older configs stored the old default `enabled: false`.
- Pushes: `PushTorrentAdded/Removed/Finished`, `PushBtStatus` uncoalesced,
  `PushTorrentUpdate` coalesced per id (250 ms).
- State: `<config>/BT/session.dat` (DHT nodes + when a session last had some; SOCKS5 looks the start servers up
  only without nodes or with ones older than `dhtNodesMaxAgeDays`, yaml only, 30), `<config>/BT/resume/<id>.fastresume`,
  written atomically; resume data every 5 min for changed torrents and at stop.
- CLI: `emulecored --add-torrent <file|magnet>`.
- Port: mapped by the app's PortMapper (`PortMapPurpose::BtTcp/BtUdp`, needs UPnP on and
  `btPortMapping`); libtorrent's own UPnP/NAT-PMP stay off. A second instance picks a free
  BT port on its first start, like the eD2K ports.
- Build without it: `-DEMULE_BITTORRENT=OFF`; the daemon then answers 503.

## Bandwidth

BitTorrent shares the global limits (`maxDownload`, `maxUpload`) with eD2K and Usenet.
Priority eD2K > Usenet > BitTorrent. The daemon's `BandwidthCoordinator` recomputes every
500 ms with the pure `planDownload()` / `planUpload()` (`core/transfer/BandwidthSplit`,
`tst_BandwidthSplit`), both built on the same two-sided split Usenet always used
(`computePairSplit`; see usenet-module.md, Bandwidth):

- Download: BitTorrent against eD2K and Usenet *together*, by `btDownloadSharePercent`
  (default 25). What the two get is then split between them by `usenetDownloadSharePercent`.
- Upload: eD2K against BitTorrent by `btUploadSharePercent` (default 25). The line is
  `UploadQueue::lineCapKB()`: USS's live limit when on, else `uploadLineKB()`: `maxUpload`, without one the upload capacity. Unlimited (capacity 0 too) = no split. Download without a limit: the download capacity is divided, only while two engines are active and the capacity is not the shipped default.
- A share is a floor while the others are busy, never a cap: an idle engine lends its whole
  share, and one pressing its cap is back at its share within ~2 s.
- BitTorrent's demand: active = a torrent downloading (or fetching metadata) / a torrent with
  peers that may upload; rates from libtorrent's `net.recv_bytes` / `net.sent_bytes`
  counters (`post_session_stats`), so protocol overhead counts, as Usenet's wire bytes do.
- Applied through `BtSession::setRateLimits()` (session caps, only on change).
  `btMaxDownloadKb` / `btMaxUploadKb` are optional hard caps on top (0 = none).
- eD2K's upload slice is `Preferences::setEd2kUploadBudget()` (runtime only). **Both** upload
  gates read it: `uploadCapKB()` (slot count) and `UploadBandwidthThrottler`. Reading only
  the throttler would keep opening slots for bandwidth eD2K no longer has.
- `globalLimitUsenet` / `globalLimitBt` / `globalLimitHoster` (default on; Options › Connection and
  the status bar speed pop-up): off takes the network out of the global limits and the split; only
  its own caps hold it, and the per-torrent clamp below is off. The caps' stored values never change.
- Per torrent: every peer is in the session's class and its torrent's, so a per-torrent limit
  never exceeds the session cap. The daemon also clamps it to the global limit (IPC and
  REST); the Options tab of the inspector caps its spin boxes the same way.
- libtorrent does not rate-limit peers on the local network (its default, kept).
- Stats (`GetStats`, `PushStatsUpdate`): `maxDownloadKb`, `ed2kBudgetKb`, `usenetLimitKb`,
  `btDownLimitKb`, `uploadLineKb`, `ed2kUploadBudgetKb`, `btUpLimitKb`; KB/s, 0 = unlimited.
- Connections: `btMaxConnections` (session) and `btMaxConnectionsPerTorrent` (the default of
  every torrent; a torrent's own "max peers" 0 means this default).
- Upload slots (#324, as qBittorrent): `btMaxUploads` → `unchoke_slots_limit` (default 20) and
  `btMaxUploadsPerTorrent` → every torrent's `max_uploads` (default 4); 0 = no limit (-1 to
  libtorrent). Per-torrent override `maxUploads` in Options… / the inspector's Options tab /
  REST `PATCH /api/v1/torrents/{id}` (0 = default), kept in the resume data like `maxPeers`.
  A changed default moves only the torrents still on the old one.
  Applies to running uploads: `fix-upload-slot-limits.patch` closes the slots above a lowered
  per-torrent limit (slowest peers first), keeps optimistic unchokes inside it and refills free
  slots while the session limit is 0. `fix-upload-slot-rotation.patch`: also with session limit 0
  a torrent's own slots go to its best peers (`seed_choking_algorithm`), a fifth of them (at least
  one) in turn to peers that wait. `allowed_fast_set_size` = 0: libtorrent's default gives
  every peer 5 pieces without a slot. Peers on the local network need no slot (its default, kept).
- Who gets the slots (#330, defaults as qBittorrent). YAML only, read at start:
  `bittorrent.seedChokingAlgorithm` 0 = round robin (libtorrent's default: a peer loses its
  slot after a minute and 20 pieces), 1 = fastest upload (default), 2 = anti-leech;
  `bittorrent.mixedModeAlgorithm` 0 = prefer TCP (default), 1 = peer proportional (TCP
  throttled while uTP peers are active).
- Toolbar Disconnect (`SetBtConnected` false): DHT off, no tracker is asked
  (`active_tracker_limit` 0, held in libtorrent by `fix-hold-trackers.patch`). Torrents, their
  peers, PEX and LSD go on; a torrent paused, removed or at quit still tells its trackers
  "stopped". Ends with Connect or any eD2K, Kad or ed3k connect by the user, and with a restart
  of the core. Trackers due meanwhile are asked within 10 s.
- Torrents sidebar, last icon ("Show more controls" only): the same for BitTorrent alone (`SetBtConnected`
  with `own`). Off by it, an eD2K, Kad or ed3k connect does not turn it on again; this button or
  the toolbar's Connect does.
- Stop: trackers are told "stopped" and waited for at most `bittorrent.stopTrackerTimeoutSecs`
  (YAML only, default 2, 0–30; libtorrent's own default is 5). 0 = not told, no wait: they list
  us as a peer until they time us out.
- Stop and slow disks: libtorrent ends only after its last disk job. `fix-abort-queued-reads.patch`
  drops the reads still queued for gone peers (writes still run). The core does not wait in place:
  `BtSession::stopInBackground()`, then eD2K/Kad stop and save, `waitForWrites()` comes last.
- At quit only jobs that would lose data are waited for, up to the 90 s quit deadline: writes
  (cached blocks too), moves, deletes, a part file's index. `BtDiskJobs` counts all jobs by kind
  and save folder (`BtJoinDiskIo` feeds it). With none of these left 2.5 s after the stop (more
  with a longer `stopTrackerTimeoutSecs`), reads and hash checks still running are left behind:
  the session's threads are not joined and `main()` ends with `_Exit` after saving, unlocking and
  flushing the logs. The log names what is waited for (every 10 s) or left; no stall reports
  meanwhile.
- LSD while `bindAddress` selects an interface: off, as libtorrent binds LSD to
  `0.0.0.0:6771` regardless. YAML only: `bittorrent.lsdWhenBound: true` keeps it on.

Options: the BitTorrent section has two pages, BitTorrent (switch, folder, queue, seeding) and
Connection (port, mapping, encryption, DHT/LSD/PEX, bandwidth shares and hard caps, connection
limits). `--options bittorrent|btconnection` opens them (`btbandwidth` is an alias of
`btconnection`).

## IP filter (§7.6)

The app's `IPFilter` stays the source of truth. `BtBridge::applyIpFilter()` hands libtorrent
the ranges it blocks for eD2K (level below `ipFilterLevel`, the rule of `isFiltered`; the
table is merged already), IPv4 and IPv6, as one `lt::ip_filter`
(`BtSession::setIpFilter`). The session keeps it across stop/start (session state does not
save it). Applied at start, on `IPFilter::filterChanged` (a load, a clear, ranges removed in
the IP Filter window; #177), and when an options save changes `ipFilterLevel` (that key also
raises `btConfigChanged`). libtorrent applies it to TCP and uTP alike and drops connected peers
the new filter blocks. Each blocked peer (`peer_blocked_alert`, category `ip_block`) is counted
(`blockedPeers()`) and logged at debug level (Torrent Verbose). Every added torrent gets
`apply_ip_filter` set (`defaultConnections`), also one whose resume data had it off.

## Sharing finished torrents on eD2K (#124, #177)

Torrents in incoming are shared like other completed downloads; outside a shared folder the
finished files are shared one by one (`BtShareGuard::Change::finished`). Pref
`btShareMode` (YAML `bittorrent: shareMode`; Options → BitTorrent → "Share finished torrents
on eD2K and Kad"): 0 = don't share, 1 = public torrents only, 2 = all (default). Public = not
private-flagged (private tracker torrents, "ALT") and not an I2P torrent. A torrent the mode leaves out keeps its file or folder
(`BtShareGuard::m_roots`, kept after removal for the session) out of the eD2K / Kad / ed3k
share through `SharedFileList::setStillWriting`, also inside incoming. A narrower mode drops
them at once (`dropNeverShared`), a wider one runs `SharedFileList::reload()`; a torrent that
turns out private once its metadata arrives is dropped then (`Change::blockedMore`). Seeding is not affected.
A file under a left-out root that an allowed torrent covers too stays shared (public root wins;
the new allowed root is rescanned, `Change::released`). With BitTorrent off the guard is fed from
the resume data (`BtSession::savedTorrents`, `DaemonApp::guardSavedTorrents`): the mode applies
and unfinished files stay out, as with the engine running. A magnet without metadata (no name)
blocks nothing: nothing is on disk yet, and its root would be the whole save dir.
The ed3k torrent join follows it for private torrents only: "all" lets them join as sets
(torrent.md §6.3 "Shared", `Ed3kTorrentJoin::setPrivateJoins`), any other mode keeps them off ed3k
and withdraws a set made before (shares, kept set, `ALIAS` records; kept on disk, back on "all").

## ed3k join (torrent.md §4, Part C)

`Ed3kTorrentJoin` (src/ed3k, `docs/ed3k-module.md` "Torrent join") joins every torrent with
metadata while the ed3k node runs. What BtSession gives it, without libtorrent types:

- `attachJoin(id, sink)` / `detachJoin(id)`: the piece checks of a torrent go through the
  sink; kept across stop/start and attached again to each new disk I/O. The join door now
  reads the piece through the inner disk I/O (16 KiB requests) after libtorrent's hash and
  hands the bytes to the hook (`BtJoinHook::pieceHashed(piece, data, done)`).
- `infoSection(id)`, `layout(id)`: the info dictionary and the files on disk.
- `addPiece(id, piece, bytes)` (`add_piece`, no overwrite: blocks a peer gave are kept) and `raisePieces` (`set_piece_deadline`).
- Signals `metadataReceived(id)` and `pieceResult(id, piece, passed)` (only for torrents with
  a join; needs `alert_category::piece_progress`).
- `havePieces(id)` (`status(query_pieces).pieces`) and signal `torrentChecked(id)`
  (`torrent_checked_alert`, joined torrents only): the join asks ed3k only for blocks of
  pieces libtorrent lacks.
- `ed3kLink(id)`: an `ed3k:file?…&bt=` link added as a magnet of that infohash, or a magnet's
  `xs` that is an `ed3k:file` link; kept in `<config>/BT/ed3k-links.json`. The GUI routes such
  links like BitTorrent magnets (`gui::isBitTorrentMagnet`).

## Torrent Creator (#191)

Shared Files › right-click › **Create Torrent...**: one complete file, several complete files of
one folder (a torrent named after the folder holding just those), or a folder from the directory
tree. Files or a folder dropped on the Torrents tab open it too (`.torrent` files are added
instead; local core only, as the dialog's own drop). Dialog after qBittorrent's (`TorrentCreatorDialog`): format, piece size (Auto, 16 KiB–128 MiB),
private, ignore dotfiles, start seeding, tracker tiers (empty line = next tier), web seeds,
comment, `source`. Fields kept in `uistate.yml` `torrentCreator`.

- Formats: **v1** (SHA-1 pieces), **v2** (SHA-256 merkle trees, BEP 52), **hybrid** (both; default).
  BitTorrent knows no other hash: there is no BLAKE3 torrent.
- The core hashes (`src/bt/create/BtTorrentCreator`, one job at a time on its own pool) since the
  files are on its disk: IPC `CreateTorrent` 820 → job id; `PushTorrentCreation` 955 (percent),
  `PushTorrentCreated` 956 (end); `GetCreatedTorrent` 822 fetches the bytes, which the GUI saves on
  its own machine (path asked before hashing); `CancelTorrentCreation` 821.
- Start seeding: `BtSession::addCreatedTorrent` (seed mode, no recheck, save path = parent of the
  content).
- ed3k on: the seeded torrent goes to `Ed3kTorrentJoin::adoptCreated` — it joins although complete,
  every piece passed, so the members get their BLAKE3 roots, the canonical set (the same one a
  downloader builds) is shared and its `ALIAS` records (btih/btmh) published. A torrent not seeded
  gets no set. Joins once the ed3k node runs (adopted while it is off: joined at its start; kept in
  memory only, a core restart before that loses it).
- Private: follows Options › BitTorrent "Share finished torrents" (`btShareMode`): "all" makes
  its set and `ALIAS` records as for a public one (torrent.md §6.3 "Shared"); "public"/"don't
  share" keeps it off ed3k and its files out of the eD2K/ed3k share while it seeds
  (`BtShareGuard`). The dialog's ed3k note says which.

## Save Torrent File (#196)

Torrents tab › right-click › **Save Torrent File…**: the .torrent of each selected torrent with
metadata (one asks a file name, several a folder; start dir shared with Search › Save Torrent File,
`uistate` `metaFileSaveDir`). IPC `ExportTorrent` 817 `[id] → {data, name}`; 404 unknown, 409 no
metadata yet / still being added / v2 piece layers not all known (a v2 magnet still downloading).
`BtSession::exportTorrent`: the info dictionary byte for byte (same info hash), `piece layers`
from `torrent_handle::piece_layers()`, current trackers with tiers and web seeds from the handle,
comment/creator/date from the session's meta cache (libtorrent 2.1 keeps them out of
`torrent_info`). Sync calls into libtorrent, on a user's request only.

## GUI (Torrents tab)

Transmission's layout, split between the tab and one inspector window:

| Where | What |
|---|---|
| filter bar | All / Downloading / Seeding / Paused / Active / Error with counts (`controls/TorrentFilterProxy`); the choice is in `uistate.yml` |
| list | `controls/TorrentListModel`, one row per torrent |
| bottom pane | `controls/TorrentListsPane`: Peers (Transmission's status letters, tooltip per letter), Trackers (status, next announce, scrape counts; Add/Remove/Reannounce, backup tiers toggle), Files (folder tree with sums, Download check box, priority menu). Follows the current row; polls `GetTorrentDetails` every 2 s while shown |
| inspector | `dialogs/TorrentDetailsDialog` (double click / Details): Info (size, location, hashes, privacy, origin, magnet, comment), Activity (transfer, piece grid with Progress/Available, dates, times), Options (speed limits, seed ratio, seed time and minimum seeds, max peers). Only what the tab does not list. Prev/Next walk the list |

Context menu "Paste Magnet Links" (and Ctrl+V) adds every magnet in the clipboard to the default
folder, started, without the Add dialog, like "Paste eD2K Links".

Desktop: Options → BitTorrent → "Open .torrent files and magnet links with eMule Qt" (on by
default, `UiState::associateTorrentFiles`, re-applied at every start like `.nzb`). The ed3k:
scheme goes with ed2k on Options → General ("Handle eD2K Links", on macOS a check box); the only
ed3k link the GUI opens so far is `ed3k:file?…bt=` (a torrent as a file set → Torrents tab),
other ed3k links are logged and dropped (ToDo in `ExternalLinkHandler`).
`FileAssociation::applyFileTypes` writes one desktop entry on Linux for every type
(`application/x-bittorrent`, `x-scheme-handler/magnet`, `.nzb`, `ed2k`, `ed3k`), so claiming one
no longer drops another, and makes it the default (`xdg-mime default`). Windows: ProgId
`eMuleQt.torrent` and the `magnet` URL protocol under HKCU; given up only while still ours. macOS declares all of them in `Info.plist.in` (rank Alternate) and the check box sets
the default app through LaunchServices — see the macOS note in `usenet-module.md`.
`--register-file-types` / `--unregister-file-types` cover all of them; the installer's uninstall
step also removes a `magnet` key of the app.

`--tab torrents --subtab N` selects the first torrent: 0-2 pane tab, 3-5 inspector tab (screenshots).

Peer letters: `T` µTP, `O` optimistic unchoke, `D`/`d` downloading / interested but choked, `U`/`u`
uploading / they are interested but choked, `K` they unchoked us, not interested, `?` we unchoked them,
they are not interested, `E` encrypted, `h` holepunched, `H` from DHT, `X` from PEX, `I` incoming.
Half-open connection attempts are not listed.

Per-torrent options (IPC 810): speed limits and max peers are libtorrent's (in the resume data,
speed limits clamped to the global limits, max peers 0 = `btMaxConnectionsPerTorrent`);
seed ratio, seed time and minimum seeds override the global ones from `<config>/BT/torrent-options.json`.
A torrent the user resumes at its limit seeds on, over restarts too (`<config>/BT/seed-limit-override.json`,
kept with the global limits of that time), until its own or the global limits change.
Minimum seeds (`btSeedMinSeeds`, 0 = off): a finished torrent stops once the swarm has that many
seeds besides us, `max(connected seeds, scrape complete - 1)`. A seed has no seed peers (libtorrent
drops seed-to-seed links), so it needs a tracker scrape; DHT-only torrents never hit it. libtorrent
does not rate-limit peers on the local network. Trackers: 811 add (last tier, no duplicates),
812 remove.

## Categories

The Transfers/Usenet category list (`categories:` in `preferences.yml`), shared, qBittorrent-style:
tabs right of the state filter (`CategoryTabBar`), the tab's view filter and the state filter on top
(`TorrentFilterProxy`), Category column, "Assign To Category" menu, drag rows onto a tab, a category
box in the Add dialogs. Tab menu: view filter, Pause, Resume, Remove… (no Stop / Resume next: eD2K's).

- stored per torrent in `<config>/BT/categories.json` `{id: index}`; 0 not stored. Same life as
  `torrent-options.json`: dropped on remove, v2 id migrated to v1, saves held during the resume read
- add (`AddTorrentFile`/`AddMagnet` field 6, `BtBridge::addTorrentData`/`addMagnetUri`): category 0 =
  `matchAutoCategory()` on the name (.torrent name / magnet `dn`); a category with its own existing
  folder is the save path when none was given. Feeds and indexer grabs pass their category
- `SetTorrentCategory` (827) relabels only: files stay (qBittorrent manual mode; Move To Folder moves)
- `SetCategories` renumbers torrents with the other stores (`BtBridge::remapCategories`); engine off:
  the file is rewritten (`BtSession::remapCategoriesOnDisk`)
- REST rows carry `category` (index)
- category names match exactly in the Sonarr/Radarr bridge, as in qBittorrent (`tv-sonarr` is not
  `TV-Sonarr`); an add whose category cannot be created (list full, 64) gets 409, not category none
- Sonarr/Radarr bridge (`WebServerArr.cpp`, qBittorrent API v2): torrents listed next to the eD2K
  files, hash = v1 (v2 cut to 40 hex, qBittorrent's way); `add` takes real magnets and `.torrent`
  uploads with `category`/`savepath`; `delete`, `pause`/`resume`, `setCategory`, `recheck`,
  `reannounce`, `setShareLimits` (→ per-torrent ratio/seed time options; 0 = the least the engine
  knows: 1 %, 1 min). `ratio_limit`/`seeding_time_limit` -2 = global, from `app/preferences`
  (`btSeedRatioPercent`, `btSeedTimeLimitMinutes`); `seeding_time` = `finishedSeconds` (what the
  engine counts)

## Per-torrent I2P mode (#231)

Torrent options › I2P: Direct only / I2P only / I2P and direct.

- libtorrent has one torrent flag (`i2p_torrent`) and one session switch (`allow_i2p_mixed`, Options › BitTorrent › I2P mixed mode). With mixed on, a flagged torrent also takes direct peers, clearnet trackers, DHT, PEX, LSD.
- So "I2P only" is strict, mixed mode or not (`BtSession::Impl::I2pOnly`):
  - flag set, I2P trackers added (not on private torrents)
  - clearnet trackers + web seeds set aside, `disable_dht|disable_lsd` set (only the ones not already on are remembered), peer list cleared
  - PEX stays on: `i2p_pex` (I2PSnark/i2pd compatible) finds more I2P peers. `ut_pex` runs through `BtPeerGate::pexPlugin`, which skips its handshake and swallows its messages while strict (an I2P peer of a mixed session may list clearnet peers). Older strict records with `disable_pex` get PEX back at resume
  - `BtPeerGate::setStrict`: direct peers refused at handshake and dropped each tick. An incoming direct peer still reaches the shared listen port and sends the info hash first
  - clearnet trackers added while strict also go aside
  - kept in `BT/i2p-only.json`; flags + trackers in the resume data
- Switching to Direct or I2P-and-direct puts it all back: trackers (by tier), web seeds, only the disable flags strict switched on, DHT re-announce.
- Add dialog "I2P only" (or the I2P-only-for-new default) = strict from the start: stripped in the add params, web seeds of the loaded torrent swept at `add_torrent_alert`. A torrent flagged only because of an `.i2p` tracker stays non-strict.
- Older flagged torrents without a strict record: I2P only while mixed mode is off, shown as "I2P and direct" while it is on, as before.
- Default trackers (#302, `btDefaultTrackers`, empty by default; Options › BitTorrent › New torrents, REST `/torrents/default-trackers`): added to new public torrents in `Impl::add` (`BtAddSource::applyDefaultTrackers`, after `applyI2p`), each in a tier of its own after the torrent's (`BtTrackerEdit::ownTiers`), duplicates skipped, I2P tiers stay last. Private and I2P-flagged torrents and candidates get none. Magnet = private unknown: always waits for metadata, then added if public and not I2P only by then. Pending state: `BT/default-trackers-wait.json`, settled on resume if metadata came in. Listed torrents never change when the list does.
- Trackers are otherwise only added by the user, except the editable I2P list. A magnet's private flag is unknown until metadata: with own trackers the list waits, public = added then, private = never. Asked-for I2P only can't wait (clearnet trackers are set aside), so the list goes in at once and comes out again if metadata says private. Pending state: `BT/i2p-list-wait.json`.
- `.i2p` HTTP (indexers, feeds, `.torrent` links): `GuardedNetworkAccessManager::routeFor` sends every `*.i2p` host (redirect hops too) to the router's HTTP proxy, ahead of the app proxy and the bound interface. Bundled router: i2pd's HTTP proxy always runs (the browser port when that is on, else a free loopback port; `I2pRouter::httpProxy()` while SAM is open). External router: `btI2pHost` + `btI2pBrowserProxyPort` (default 4444). No router: not sent (held reply), and a redirect hop gets a dead loopback route, so the name never reaches DNS. `.i2p` requests wait at least `kI2pMinTimeoutMs` (120 s) for a lease set lookup. Set by `DaemonApp::applyI2pHttpRoute` on each router state change.

## Watch folder

`btWatchDir` (Options › BitTorrent › New torrents, YAML `bittorrent.watchDir`, sanitised like `usenetWatchDir`): `.torrent` files dropped there are added as from the Add button without the dialog (default save folder, I2P and stop-after-metadata defaults), then moved to `_processed/` (added or duplicate) or `_failed/` (not a torrent, over 30 MiB). `BtWatchFolder` derives `WatchFolder` (core/files), as `UsenetWatchFolder` does: settle 2 s, rescan 30 s, 3 attempts on a transient failure. Waits while the session is off. Kept out of the share like the other own folders.

## Logging

`BtSession::drainAlerts()` forwards libtorrent's own alert lines (`what: message`) to `emule.torrent`
(`logTorrent*`): the GUI's **Torrent** log tab after Usenet, shown while `btEnabled`, and the `_Torrent.log`
file. Severity by alert category: error → warning, dht / ip_block → debug, rest → info.
`performance_alert`: once a minute per torrent and kind; `upload_limit_too_low` /
`download_limit_too_low` → warning (a setting to fix, #87), the rest → debug (a fast peer). Debug lines go
to the **Torrent Verbose** tab, shown while `btEnabled` and `btVerboseLog` (Options › Extended › Verbose,
independent of `verbose`; filter rule `emule.torrent.debug`), else dropped. Skipped as a firehose:
`piece_progress` alerts, `session_stats`, `state_update`, `dht_stats`, incoming `dht_get_peers` /
`dht_announce`. eMule's own summaries ("BitTorrent: added …", errors) stay in Log. Tab hidden:
info/errors to Log, warnings to Verbose.

`max_out_request_queue` = 1500 (libtorrent 500): most 16 KiB block requests in flight to one peer. The
queue is sized to rate × `request_queue_time` (3 s), so 500 capped a peer at ~2.7 MB/s and posted
`outstanding_request_limit_reached` each second; 1500 ≈ 8 MB/s.

## Statistics

`BtCounters` (`core/stats/NetworkCounters.h`) follow the Kad pattern: the session half lives in
`Statistics::btSession()`, the banked half in `Preferences::cumBt` (YAML `statistics.cumBt`), so
reset, backup and flush need nothing BitTorrent-specific. `BtSession` folds the deltas of
libtorrent's session counters (`net.*_bytes`, `net.*_payload_bytes`, failed/redundant bytes,
`peer.num_peers_connected`) in at each `session_stats_alert`, i.e. at the coordinator's 500 ms
`demand()`; max rates use the 2 s window. Added counts user adds only, Completed only a torrent
that was downloading (libtorrent also posts finished for a seed loaded at start).

IPC `GetBtStats` (819) answers with the engine off too; the GUI's Statistics tree shows a
BitTorrent root (last) with Session, Cumulative and Torrents, hidden when the core has no BT.

Rates (§7.8): the daemon hands `StatsHistory::setBtRateSource` a reader of the payload rates
(`BtBridge::ratesKb`, cleared before the session goes). Each graph sample appends `btDown`/`btUp`
after `usenetDown` (`GetStatsHistory` fields 15/16): a BitTorrent line in the Download and the
Upload graph, colours 16/17 in Options → Statistics. The toolbar graph's samples and `GetStats`'
`rateDownBt`/`rateUpBt` make status bar, title, tray (tooltip and meter) and MiniMule show the
totals of eD2K, Usenet and BitTorrent. Overhead in the status bar stays eD2K's; the web graphs stay
eD2K-only.

## REST API (`/api/v1/torrents`)

Only a BitTorrent build has these routes; without `EMULE_HAVE_BITTORRENT` they are absent
(404, not in `/capabilities` or the OpenAPI document). Core declares `webserver/TorrentWebBackend`;
the daemon's `DaemonTorrentWebBackend` sends every call through `BtBridge::handleRequest`, so the
GUI and REST share one implementation. `docs/openapi.json` is the default build's contract;
`tst_WebServer` drops the torrent paths before comparing in a BitTorrent build.

| Route | What | Answers |
|---|---|---|
| `GET /api/v1/torrents/status` | engine: running, port, DHT nodes, rates | `200` |
| `GET /api/v1/torrents[?filter=all\|downloading\|seeding\|paused\|active\|error]` | paged rows, state by name, no piece map; empty while switched off | `200 {items, total, offset, limit}` |
| `POST /api/v1/torrents` | `{magnet, paused}` as JSON, or the `.torrent` as the body (`?paused=`); saved to the BT download folder | `200 {id, outcome}` · `400` · `409` duplicate · `503` |
| `GET /api/v1/torrents/<id>` | row + `options`, `pieceMap`, `availabilityMap` (base64url; empty while seeding) | `200` · `404` |
| `PATCH /api/v1/torrents/<id>` | options, only the fields sent: `downloadLimitKb`, `uploadLimitKb`, `maxPeers`, `ratioMode`/`seedTimeMode`/`minSeedsMode` (`global`\|`unlimited`\|`custom`), `ratio`, `seedTimeMinutes`, `minSeeds` | `200 options` |
| `DELETE /api/v1/torrents/<id>?confirm=true[&deleteFiles=true]` | remove | `200` · `400` |
| `GET /api/v1/torrents/<id>/files` · `peers` · `trackers` | the bottom pane's lists | `200 {items}` |
| `PATCH /api/v1/torrents/<id>/files` | `{files: [index…], priority: 0-7}` (0 = skip) | `200 {items}` |
| `PATCH /api/v1/torrents/<id>/trackers` | `{add: [url…], remove: [url…]}`; http(s)/udp only | `200 {items}` |
| `POST /api/v1/torrents/<id>/pause` · `resume` · `recheck` · `reannounce` | action; the list shows it within ~1 s | `200` · `409` refused |

Per-torrent routes answer `503` while BitTorrent is switched off and `404` for an unknown id.
MCP tools: `torrents_list`, `torrents_get`, `torrents_add_magnet`, `torrents_set_options`,
`torrents_remove`, `torrents_files`, `torrents_set_file_priority`, `torrents_peers`,
`torrents_trackers`, `torrents_edit_trackers`, `torrents_action`.

## Build

- On in every build (`EMULE_BITTORRENT` defaults to ON; CI, Docker and the scripts pass it
  explicitly). `-DEMULE_BITTORRENT=OFF` builds without it.
- `find_package(LibtorrentRasterbar 2.1 CONFIG)` first (vcpkg `libtorrent` ≥ 2.1.3, Homebrew),
  else FetchContent v2.1.3 **static**, ABI 100, without WebTorrent. Headers are system
  includes. Link the exported target: it carries `TORRENT_ABI_VERSION`.
- FetchContent needs Boost ≥ 1.74 headers (a CMake config, or a bare tree under `BOOST_ROOT`
  / the prefix path). Missing → configure stops (`FATAL_ERROR`); it no longer drops to OFF
  quietly. CI: pinned Boost 1.92 headers from `scripts/build-linux-deps.sh` /
  `build-macos-deps.sh` (windows-3rd: zip + `BOOST_ROOT`), Docker: apt `libboost-dev`.
- libtorrent uses the same OpenSSL as the rest (3.5, which QUIC NAT-T needs).
- ABI 100 has no `torrent_info::comment()/creator()/creation_date()`: BtSession keeps them
  from the add parameters (`Impl::meta`).
- Homebrew's target adds `TORRENT_USE_ASSERTS` in Debug although the library is a release
  build; that changes class layouts and crashed `tst_BtLocalSwarm`. CMake strips it from an
  installed target.
- qmake: `src/bt/bt.pro` (a subdir of `eMuleQt.pro`, needs an installed libtorrent); the daemon
  and GUI `.pro` files define `EMULE_HAVE_BITTORRENT`, `ed3k.pro` too (the torrent join). The
  qmake `tests/tests.pro` is a single-binary listing that does not link; the tests are CMake's.
- Visual Studio: `src/bt/emulebt.vcxproj`; the tests under the `Tests\BitTorrent` folder of
  `src/eMuleQt.sln`: `tst_BtSmoke`, `tst_BtLocalSwarm`, `tst_Ed3kTorrentJoin` (needs
  `EmuleEd3k`), `tst_TorrentLinks`, `tst_TorrentListModel`, `tst_TorrentDetailsGui`. They are
  generated from `tests/CMakeLists.txt`; after a change there run
  `python scripts/generate_test_vcxprojs.py`. The libtorrent defines (`EmuleBtDefines` in `QtVersion.props`) are a guess of
  what the vcpkg port builds with and are not checked on Windows yet.

## The join door (BtJoinDiskIo)

- Hooks are attached by info hash (`info_hash_t::get_best()`, what libtorrent puts into
  `storage_params`), before or after the torrent is added.
- A verdict given at once is handed back in place; a later one waits for the pump plugin,
  which libtorrent ticks on its network thread (`tick_interval`, 500 ms). No Boost.Asio call
  is made from our code: posting to libtorrent's `io_context` from one of our units crashed
  in the scheduler, with the Homebrew dylib and with a static build alike. Cause not found;
  layout and defines matched.
- A spoiled piece fails in libtorrent, which blames its peers: a peer that alone sent a
  failed piece is banned at once. v2 block hashes are spoiled too, so a v2 torrent blames by
  block.

## Tests

- `tst_BtSmoke`: ids, magnet detection (also `ed3k:file` links with `bt`, `xs`), inputs,
  start/stop, rate limits and demand.
- `tst_BtTorrentCreator`: v1/v2/hybrid, folder order and dot files, a folder subset, fields and
  tiers, refused names, cancel, seeding what was made, export of a seeded torrent (same hashes, v2
  piece layers, tiers). `tst_Ed3kTorrentJoin::createdTorrentGivesItsSet`:
  a created torrent's set equals a downloader's.
- `tst_BandwidthSplit`: the eD2K/Usenet/BitTorrent plans for download and upload.
- `tst_BtLocalSwarm`: two sessions on loopback (no network): magnet with metadata exchange,
  duplicate add, a hook that passes every piece (at once and later), a spoiled piece counted
  as failed, resume after a restart; peer letters, availability, tracker add/remove, and
  per-torrent options across a restart.
- `tst_WebServer` (`restTorrents*`): the REST routes against a fake backend; without
  BitTorrent, that they are absent.
- `tst_StatisticsPanel` (`bitTorrentBranch*`), `tst_Preferences` (`bittorrent_v3SwitchesOn`).
- `tst_TorrentDetailsGui`: filter buckets, Files tree and check boxes, peer letters, backup
  trackers, the inspector's labels, grid and Options round trip.

## Not done yet

- ToDo: Visual Studio projects for `tst_TorrentDetailsGui` (and the other BitTorrent GUI tests)
- ToDo: a Torrents page in the web UI (the REST routes exist)

## Two torrents of one name

libtorrent saves under the name in the torrent, so two torrents both called `Movies` shared one folder and, for equal file names, one file. A new torrent whose name is taken by a listed one is saved as `Movies (2)` (single file: `film (2).mkv`).

- `session/BtRoots` knows each torrent's place. Decided in `BtJoinDiskIo::new_torrent`, before libtorrent looks at any file; for a magnet that is when its metadata comes. The new root is libtorrent file renames (`renamed_files`, `mapped_files` in the resume data).
- The row's name and the file paths carry the new root, so `savePath/name` is always where it is. An exported .torrent keeps its own name.
- Only listed torrents count, not what is on disk: a torrent removed and added again finds its files.
- A folder picked in the add dialog (or sent over the API) is taken as it is: cross-seeding from the same files stays possible. A category's own folder is not picked.
- `moveStorage` to a folder where the name is taken renames first, picked or not, and moves only once every file is renamed.
- Torrents list › **Rename…** ("Show more controls" only, IPC `RenameTorrent` 829): another name for that folder or single file. Refused: a name on disk no torrent uses, or a single file's. Files inside keep their names.
- The name of another torrent's folder shares that folder. First `clashingPath` compares both file lists (missing files too; a file where the other has a folder; case on Windows/macOS), then a worker looks for files of nobody's torrent. One clash: refused, its path in the answer. Move and remove take only the torrent's own files. Moved elsewhere where the name is taken: `Name (2)` as always.
- In a shared folder `BtShareGuard` judges by file (`setFiles`): a private torrent's file is not let out by a public torrent next to it, an unfinished torrent does not hold back a finished one's.
- A rename is all or nothing (`BtSession::Impl::RootRename`): the name is held, libtorrent answers per file, one failure (locked file) takes the others back. At stop the answers are waited for.
- Magnets still waiting for metadata: `own-folder-wait.json`. Torrents mixed by older versions stay as they are.
- Test: `tst_BtRoots`.

## Locate Files (#224)

Torrents list › context menu › **Locate Files...**: a folder on the core's disk is searched for the torrent's unfinished files, so data you already have is not downloaded again. No blake3 record is needed.

- Match: size, then the torrent's own hashes (`session/BtLocateFiles`). v2/hybrid: the file's merkle root. v1: every piece touching the file. A piece shared with a neighbour needs that neighbour too (found, or on disk); otherwise the file is not linked, because libtorrent would later write that piece into the original. Its proved whole pieces are copied into the download instead (`add_piece`, 16 MiB batches read on a worker, libtorrent hashes again); the original is only read. Reply field `copied`.
- Link: files stay where they are (`rename_file` to the absolute path). Sequence: pause, partial moved to `<name>.located-old`, rename, partial deleted, recheck, previous state restored. `rename_file` refuses while a file is at the old path.
- Persisted: `located-files.json` and the resume data.
- **Remove with files keeps found files.** libtorrent's `delete_files` follows absolute renames, so such a torrent is removed with `delete_partfile` and only files under the save path are deleted (`torrent_deleted_alert`).
- `move_storage` leaves found files where they are. IPC `LocateTorrentFiles` = 823. Test: `tst_BtLocateFiles`.
