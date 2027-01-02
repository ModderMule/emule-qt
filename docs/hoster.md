# Hoster downloads (ed3k `hoster` extension)

Downloads from links at file hosters, verified under ed3k roots. Spec:
[`ed3k-spec/extensions/hoster.md`](ed3k-spec/extensions/hoster.md). Design notes:
[`ed3k-spec/docs/hoster-resolver.local.md`](ed3k-spec/docs/hoster-resolver.local.md).

## Pieces

| Piece | Where | Does |
|---|---|---|
| packmule hoster service | `libs/packmule/src/ext/hoster*.rs` | canonical links, `ALIAS` scheme `url`, link fields, block verification, result codes |
| `ed3k_link_id`, `ed3k_link_alias_same` | `libs/packmule/crates/packmule-ffi/src/pure.rs` | the id of a link (for the §4 lookup) and its `SAME` record (published when hoster links are published) |
| `ed3k_link_share` | `libs/packmule/crates/packmule-ffi/src/links.rs` | §2/§4.1: the links of a shared root go with its `SOURCE` record and to downloaders (`FileStatus.links`); empty stops |
| `Ed3kHosterJoin` | `src/ed3k/` | the host side: items, §4 lookup, answers to `LinkResolve`, feeds the resolver's part file in, writes verified blocks, moves the file to incoming |
| `Ed3kResolver` | `src/ed3k/Ed3kResolver.h` | the interface: match, check, open, expand (+ `expandDeep`), accountCheck, sites, puzzles |
| `Ed3kFolderLinks` | `src/ed3k/` | `SET` records of the folder links the grabber expanded (see "Published folder links"), `folders.json` |
| `Ed3kFolderLookup` | `src/ed3k/` | `SET` records others published of a folder link (see "Folder links others published"), `folders_found.json` |
| `Ed3kLinkGrabber` | `src/ed3k/` | the Link Grabber list: crawls through the resolver, checks and downloads through the join, `linkgrabber.json` |
| `Ed3kJdResolver` | `src/ed3k/` | the JDownloader sidecar: JSON lines over a loopback socket (token via stdin, then stdin closed); installs `resolver.zip` |
| `Ed3kResolverUpdater` | `src/ed3k/` | newer `resolver.zip` from the update manifest (`hosterResolver`), see "Plugin updates" |
| `Ed3kJavaRuntime` | `src/ed3k/` | finds Java 17+, else downloads Temurin 21 into `Config/ed3k/java/jre`, or `<sharedPluginDir>/java/jre` (an older `<eMuleQt>/runtime/jre` is moved there) |
| `Ed3kFfmpegTool` | `src/ed3k/` | ffmpeg + ffprobe for HLS/DASH links: found (PATH, Homebrew, winget, ...) or fetched from the update manifest (`ffmpeg`) into `Config/ed3k/ffmpeg`, see "ffmpeg" |
| sidecar driver | `tools/hoster-resolver/` | Java, GPL v3+: JD's plugins unmodified, `SingleDownloadController` subclass, puzzle solver |
| IPC | `src/daemon/Ed3kHosterBridge.*` | requests 1100-1108 (1107 GetHosterStats, Statistics branch; 1108 CheckHosterLinks), 1210-1218 (Link Grabber), pushes 1150-1154, 1159 (PushHosterLinkCheck) and 1190 (PushLinkGrabber), `hoster` map in `GetEd3kStatus` |
| GUI | `panels/HosterPanel`, `dialogs/HosterPuzzleDialog`, Options › ed3k › Hoster | list, add links (dialog, or Paste links from the clipboard), image puzzles, settings, accounts; web search rows' Download (`MetaResultActions`, `WebLinksDialog`) adds one item per file with its mirrors, only while `enabled` (else the links window, as Details... opens it); the links dialog checks its links (Status column; with the ed3k node off the resolver checks them itself, `pumpDirectChecks`); check boxes pick what its Download takes ("Download (all)" / "Download (n)"), and a context menu has Download, Check Selected and Uncheck Selected |

## Flow of a pasted link

1. **match**: a JD plugin that takes the link (crawler plugins first, as JD does). None: *No resolver*,
   unless the link is a plain web link (see "Plain web links").
2. **The user's switch** (§3), on by default, no confirm dialog: with "Allow downloads from file hosters"
   off the item waits as *Needs you*. Hosters run on the ed3k node: the Hoster tab shows, the resolver is
   unpacked and Java looked for only while both `ed3k.enabled` and `ed3k.hoster.enabled` are on
   (`Preferences::hosterDownloadsOn`). Off: `Config/ed3k/resolver/plugins` is removed (#88).
3. **§4 lookup**: `ALIAS` records of the link's `url` id. A root found: an ed3k download of it with
   Kad sources, and the link as one more source; the first block from the link tests the claim.
   Skipped while the node has no contacts; given up after 45 s. See "Links known in ed3k".
4. **§4.1 rootless**: no root: check (name, size), then the file is downloaded whole and its
   root computed at the end.
5. The core asks the resolver (`LinkResolve`); the sidecar writes `<temp>/ed3k-hoster/<id>/jd-<link>/data.part`;
   the join reads it as it grows and hands it in with `linkData`, in order, then `linkEnd`.
   That folder is scratch of one run (removed at start).
6. Rootless and the hoster told a checksum (md5, sha1, sha224-512, crc32, crc32c): the core's file
   is hashed in the background first (*HashChecking*); the link's vouch waits for it. A mismatch,
   or JD's own check failing (error code `hash`), drops the bytes: *Failed* / `HashMismatch`, next
   mirror, never published. A md5, sha1 or sha256 that matched is published as an `ALIAS` of its own (hoster.md §4.1,
   `Entry::hashName`) while a link of the file is, and looked up after the Check when the link has no record; a root found
   by it is judged by the links' blocks and the whole file's hash. Only the told type is ever computed.
7. Complete: the file moves to the incoming folder; eMule's shared files take it from there.

## Files

- Unfinished item: `<temp>/<key>.hoster.part` (bytes at their offsets) and
  `<temp>/<key>.hoster.part.met` (JSON: `format` `ed3k-hoster-met`, `v` 1, url, host, name,
  size, added, root, state, reason, mirrors, mirrorNo, pkgName, `have` runs, links). key = 16
  random hex, fixed for the item's life. No item id, no absolute path, no account data.
- Disk work has one thread per drive (`utils/DriveTable`, the mount table; partitions of one disk,
  datasets of one ZFS pool and same-sized shares of one NAS are one drive): block writes
  (`BlockFileWriter`), ed3k upload and feed reads (`Ed3kDriveReads`, uploads first), whole-file checks
  (`HashReads::drivePool`). A stuck cloud mount holds up only its own files. State files (`.met`, `.hash`):
  8 threads per drive, small and latency bound on a mount.
- New items go to the temp dir on the disk of their dest folder (completion = rename), else the
  first; "Move to" uses the temp dir on the chosen folder's disk if there is one. Every temp dir is scanned for `*.hoster.part.met` at
  `setConfig` and `start()`. Copying both files into a temp dir of another node carries the
  download over (part file = the one beside the .met; package joined by name). A key or link
  already an item is skipped.
- Rooted items go on from `have`; without the part file they start over. Rootless ones go on
  from `wholeAt` (in the .met): the hash state saved in `<part>.hash` (`hashSaveDelay`) when it
  is of the same link and fits the file, else the kept bytes are hashed again (proxy items save
  no `.hash`).
- Complete and removed items: the .met goes. `Config/ed3k/hoster/items.json` keeps only complete
  items; unfinished rows of older versions are not taken over.
  Written when a complete item changed, came or went. A recheck that only moves a link's `checkedAt`
  waits up to 10 min and shares one write.

## Mirrors

A web search row's file can have several links (`AddHosterLinks` field 1: `[[url, mirror…]]`).
One item per file; `Item::mirrors` holds the links not tried yet (saved with the item).
The tick moves to the next one (`mirrorDue`) when the current link is:

- hard failed: *Gone*, *No resolver* (no plugin), *Failed* (not a disk error)
- stuck: *Needs you* for a login, a puzzle (browser, skipped, wrong answer, puzzles off) or a
  block; a hoster wait over 5 min

Never for a cause no mirror changes (hosters off, no/unready resolver, no node), never Paused
or Queued. Verified blocks under a root stay, so the next mirror is checked against the same
root. The last mirror keeps its state; Resume retries it. `Item::tried` keeps the links already
left (saved). **Retry** (context menu, `HosterAction` op `retry`, `Ed3kHosterJoin::retry`) starts over
from the first link and drops the skip of its hosters, so their puzzles show again. Enabled for
Waiting, File removed, Needs you, No resolver, Failed. Host column tooltip: *Mirror n of m*.

**Order** (`rankMirrors`, in `addMirrored`; stable): offline links last, then the account tier
(2 premium with traffic left and not expired, 1 any other account, 0 none; `accountTier`), then
links checked online before unchecked ones, else the page's order. Pasted links have no mirrors.

**Account tier**: the join checks each stored login (`accountCheck`) once on start and when the
accounts change. After that, only logins of hosters with active downloads (any state but Paused,
Complete, Gone, Failed) are checked again for traffic left, every `accountCheckHours` (default 3);
the same applies to multi-hosters that take an active download's hoster. Failed checks retry
after 30 min. Options › Accounts checks logins older than 1 h while it is shown; the manual check
there fills the same cache.
In memory only. A login that failed to check counts as an account (1), one found not valid as none.

**Premium ran out** (`Ed3kHosterCatalog::noteAccount`, as JDownloader's `checkAccountUpOrDowngrade` and
`BannerRotation.notify`): a check that finds a login free or expired after one that found it premium
logs a warning to the status bar, always, and stores `expiredAt` in `sites.json` until the login is
premium again. A refused login or a check without an answer says nothing. K2SApi (k2s.cc,
tezfiles.com, fboom.me) called premium logins free when their stored token was refused: it logs in anew,
then reads the refusal as the account's data. The sidecar's `AccountInfos.fetch` asks once more with the
new token; refused again = no answer. With no traffic left K2SApi throws: the sidecar tells the account
from the reply (premium, 0 B left). Any other `AccountUnavailableException` = `unavailable`, no answer,
not a refused login. A login past its date is
checked also without active downloads. The GUI gets `expiredAt` with the check's push and the status
(so also when it connects later) and asks *Renew your X premium account* (Yes opens
`HosterPanel::renewUrl`, the hoster's root for now, affiliate links go there), at most once in 30 days
per hoster, not when another login there is still premium. Options › ed3k › Hoster, Accounts: *Ask to
renew expired premium accounts*, `uistate.yml` `hosterRenewAsk`, **default on**. JDownloader's second
window, a day before the end, is not built.

**Full link table**: the ed3k core holds 4096 links; every unfinished item keeps one. When it is full,
the item waiting longest for another hoster's quota lets go of its link (it keeps its wait), else the
new one waits as Busy and tries again after 1-4 min. Was: Failed for good with "busy (-16)"; those go
on at the next start.
Its table of files with links handed out (`maxSharedLinkFiles`, linkShare) is apart: when full, further finished
items keep their links back and one a minute is tried until there is room; logged once, not per item.

**Traffic total**: JD's `getTrafficMax()` is `max(left, set max)`, so a plugin that finds no total
(e.g. an API with only `traffic_left`, or a page layout the plugin predates) reports max = left
("38 of 38 GB"). Each valid check notes its traffic left in `Ed3kHosterCatalog::trafficPeak`
(per site and login, `sites.json` `peaks`: `[bytes, since]`); while max ≤ left the most left seen
in the last 24 h stands in as the total (`Ed3kHosterJoin::setTrafficPeak`, wired in the bridge).
A total the plugin tells always wins. Options, the proxy budget and `sites.json` see the result.

**Streams per hoster** (`streamsAt`): tier 2 opens as many links at that hoster at once as JD
allows the account (`maxDownloads` of the account check: `getMaxSimultanDownload`, i.e. what the
plugin's `fetchAccountInfo` set, else `getMaxSimultanPremiumDownloadNum`), capped by `maxStreams`;
unlimited or unknown → `maxStreams`. Any other tier, or a login not checked yet: 1. The join tells
the core before each open (`ed3k_link_streams`; the core keeps 1 otherwise). `maxPerHoster` (off by
default, like JD's "max downloads per host") caps this too, so one hoster cannot take every one of
`maxStreams` and links of other hosters start; JD, like us, fills its global slots in list order
and stops no running download. Lifetime accounts
count as premium. One connection per file (`setChunks(1)`): the part file is read in order.

**Hoster domains**: a login matches its domain, subdomains and "www.", and every other domain of
the same hoster. The resolver names them from JD's plugin (`LazyHostPlugin.getSitesSupported`):
`sites` for each account host (on start / account change, once), and `match` adds `sites` for a
hoster plugin. E.g. a login for `rg.to` counts for `rapidgator.net` and `rapidgator.asia` links,
checked or not (`siteOf`). An older resolver without `sites`: own domain and subdomains only.

## Packages

Items added together can form a **package**: one row in the Hoster tab with the items as
children, and one folder under incoming (`<incoming>/<package>/`) their files move to.

- A web search row's Download (`MetaResultActions`, `WebLinksDialog`): always a package named
  after the row, even with one file.
- Add links dialog: the optional *Package Name* field. Empty: plain items, as before.
- A folder link's files (`Ed3kHosterJoin::replaceFolder`): they take the folder item's place, no
  dialog, as in JD. In a package: that one. Else the packages JD's crawler names, else one named after
  the folder. Priority, "Find links on ed3k", passwords, kept entries, *Download to* and paused are the
  folder item's; its mirrors are dropped (another link of the folder is no mirror of one file). Folders
  in folders open too (5 levels). The row stays (`Reason::Folder`, *Folder: n links*) only when the list
  is full or no link is usable; *Retry* expands it again, also rows of older versions.

`AddHosterLinks` field 2 `package` (name) makes a new package; field 3 `packageId` joins an
existing one and wins. The same name twice is two packages that share a folder. Items carry
`packageId`/`package` (`Item`, `items.json` keys `pkg`/`pkgName`, the IPC item map); the GUI
builds the package rows from them and sums size, progress, speed and states. The name is a
folder name: `/` and `\` become `_`. Removing an item with its file removes the package folder
once it is empty. Actions on a package row act on all its items.

### Priority (as JD)

Context menu *Priority* (Highest … Lowest, 7 levels = JD `Priority` −3..3) and a *Priority*
column. A package row sets the package's priority, an item row its own; an item at *Default*
follows its package (JD `DownloadWatchDog.sortActivationRequests`). Items later added to a
package take its priority. Running downloads keep going: priority only picks which queued item
gets the next free stream.

- Core: `Item::priority` / `packagePriority` (each item holds a copy of its package's), `.met` /
  `items.json` keys `prio` / `pkgPrio` (absent = 0). `setPriority()`, `setPackagePriority()`.
- Start order: the tick asks due Queued/Waiting items highest first (stable: list order within
  one level); start after a restart too. `askOpen()` yields a free stream to a higher queued
  item that could take it now (`streamTakenBy()`: its hoster not full, not just refused Busy by
  the core), waking it; the yielding item is asked again next tick.
- IPC: `HosterAction` `[[ids], "priority", prio]`, `[[packageIds], "packagePriority", prio]`;
  item map fields `priority`, `packagePriority`.
- Link Grabber: same menu and column (`Package::priority`, `Link::priority`, `linkgrabber.json`
  `prio`); `SetGrabberPriority` (1227) `[packageIds, linkIds, prio]`. A new package of moved
  links takes the first source package's. Start Downloads hands them over (as JD): the new
  hoster package gets the package's, links their own (`Backend::prioritize`, matched by url).
- Web UI (Hoster page): *Priority* column, a level select + *Set Priority*. A fully ticked
  package (`pkgs=`) sets the package's, ticked items outside such packages their own.
  REST/MCP: `POST /api/v1/hoster/{id}/priority` `{priority, package?}` (`hoster_priority`);
  `GET /hoster` rows carry `priority` / `packagePriority`.
- Not done: JD's Ctrl+click "package and all its links"; a web Link Grabber (the web UI has none).

## Link containers (DLC, RSDF, CCF)

A container file holds hoster links, often with package names and archive passwords. Ways in:
the Hoster tab's *Open DLC...* button and context menu entry, a drop on the Hoster tab or anywhere
on the main window, the desktop (Finder, double click, command line argument) once *Open .dlc files
with eMule Qt* is on (Options › ed3k › Hoster; `uistate.yml` `associateDlcFiles`, default off,
claimed only while hoster downloads are on; `FileTypes::dlc`, bit 8 of `appliedFileTypes`).

- GUI → `OpenHosterContainer` (1109) `[fileName, data, grab]`, at most 4 MiB: the bytes travel, so a
  remote GUI works. The daemon writes `<temp>/ed3k-hoster/containers/<token>-<name>` and asks the
  sidecar's `container` op; the file is deleted after. Needs no ed3k node, only the resolver.
  Field 3 `add` (the phone app): the links go straight into the downloads, no push, no dialog; the answer
  comes once the container was read (`{added}` or the error).
- The sidecar calls JD's container plugin (`org.jdownloader.container.D` for DLC). DLC asks
  `service.jdownloader.org/dlcrypt/service.php` for the key (`srcType=dlc&destType=jdtc6`, as JD
  does; one request per file). The service refuses for a few minutes after many files: code `limit`.
- Result → `PushHosterLinks [0, links, {token, fileName, code, text}]`. The GUI's
  `HosterContainerLinksDialog` (Add Links dialog, a check list in place of the links box): *Package
  Name* prefilled with the file's base name (Click'n'Load: the page's package, else its host), the
  container's passwords, *Download to* (kept: `addDir` in Settings), *Add paused*. A name: all checked links in one package;
  emptied: the container's own packages, as listed (`[package]` row prefix). Passwords go with the items (`AddHosterLinks` field 4, `Item::passwords`,
  `.met`/`items.json` key `passwords`) and the unpack tries them after the empty one.
- Test files: `data/dlc/archive-*.dlc` (gitignored), made with JD's own `srcType=plain` call
  around archive.org links; `live_jdResolverOpensContainers` opens every file there.

## Click'n'Load

Link sites and browser add-ons hand links to JDownloader at `http://127.0.0.1:9666` (Click'n'Load 2,
JD `org/jdownloader/api/cnl2`). The **GUI** answers there, so the browser and the port are on the
same machine even when the core runs elsewhere. Switch: Options › ed3k › Hoster › Desktop *Accept
links from web pages (Click'n'Load)*, `uistate.yml` `clickNLoad`, **default on**. It listens only
while hoster downloads are on (core status), on `127.0.0.1` and `::1`. A port in use (JDownloader
runs) is logged once and tried again every minute. Port: `uistate.yml` `clickNLoadPort`, default
9666, no GUI (pages only post to 9666; other ports are for testing next to a running JD).

- `ClickNLoadServer` (src/gui/app): `/jdcheck.js` (`jdownloader=true;`, what pages look for),
  `/jdcheckjson`, `/crossdomain.xml`, `/flash` (`JDownloader`), `/flash/add` (`urls`),
  `/flash/addcrypted2` (`crypted` + `jk` or `k`), `/flash/addcrypted` (DLC as base64),
  `/flash/addcnl` (JD's `CnlQuery` JSON: `urls`, `crypted`, `jk`/`key`, `passwords`, `packageName`,
  `source`/`referrer`; as the first query/form value or an `application/json` body, raw, `[obj]`
  or `{"params":[obj]}`; `comment`/`dir`/`autostart` ignored; with `callback` an empty script, as
  JD never calls back). Fields
  `passwords`/`passwords[]`, `package` (JD's ` - site.tld` cleanup), `source` (else Referer/Origin).
  CORS `*` and the Private Network Access preflight, like JD. Answer `success` / `failed <why>`
  after the core answered. Bodies over 6 MiB, chunked bodies and other paths are refused.
- GUI → `AddClickNLoad` (1139) `[urls, crypted, jk, k, package, passwords, source]`; a DLC post goes
  as `OpenHosterContainer` `clicknload.dlc`. 1139 is inside the filter lists' block, so
  `Ed3kBridge` asks the hoster bridge before the filter one.
- Core: `Ed3kHosterJoin::openClickNLoad()`. The encrypted part becomes JD's
  `https://dummycnl.jdownloader.org/#<hex of {crypted, jk, k, source}>` and goes through the
  sidecar's `expand` op: JD's `DummyCNL` crawler runs `jk` in Rhino for the AES-128-CBC key (key =
  IV) and decrypts; LinkCrawler resolves the links. No sidecar change. Plain links skip the sidecar.
  At most 4 posts read at once (any page can post); the post's package and passwords go on each link.
- Result → `PushHosterLinks [0, links, {token, cnl: true, source, code, text}]`. Only the GUI that
  sent the post (its token) shows the container dialog (*Links of <site>*: pick links, *Package
  Name*); the main window comes forward on the Hoster tab. Nothing is added without that dialog, so
  a page can only ask. Failure: code `invalid` (nothing decrypted or no plugin takes the links).
- Tests: `tst_ClickNLoadServer` (endpoints on real sockets), `tst_Ed3kHoster` `clickNLoad_*`,
  live `live_jdResolverClickNLoad` (an archive.org link encrypted with a known key, via `jk` and `k`).

## Plain web links (#202)

`genericHttp` (`ed3kHosterGenericHttp`), **default on**, Options › ed3k › Hoster *Download plain web
links no hoster plugin takes*. Sidecar op `setGeneric {on}` (hello `generic: true`; protocol stays 2,
an older sidecar answers "unknown op" and keeps refusing such links), sent at start and on change.

- **match**: site plugins first (crawler, then host). None, and the link is http(s) with a host that is
  no literal non-public address or local name: host `DirectHTTP` plus `generic: "file"` (the path names
  a file: JD's "http links" pattern) or `"any"`.
- **crawl** (check, open, plain expand): such a link goes in as `directhttp://<url>`, so DirectHTTP takes
  any URL; it refuses an HTML/JSON page itself (no file, *gone*). Direct links a site decrypter or a deep
  crawl finds are kept now too (they were dropped as generic before).
- **Join**: `Item::generic` (saved as `generic`). The host column keeps the site (per-site stream limit,
  accounts); no §4 lookup (rootless at once, the ask would name the URL); the own link is never vouched,
  published or handed out: the URL may carry a private token. The root is kept, so the file is still
  shared like any other.
- **Clipboard**: only `generic: "file"` links are grabbed; a copied page URL is ignored.
- **Address guard** (`AddressGuard`): JD's global proxy selector is wrapped (first hop of every
  request, all plugins). JD picks the route once per request and a redirect inherits it, so the
  plugin's browser is a `GuardedBrowser` (checks every `createHTTPConnection`: each redirect hop,
  the download, clones) wherever the plugin keeps JD's plain `PluginBrowser` (DirectHTTP and most
  others; a plugin with its own browser class keeps it). `GuardedSockets` (AppWork `SocketFactory`) checks
  every direct HTTP socket at its connect, whatever opened it: the address checked is the one connected to. A refusal JD
  swallows (DirectHTTP says *gone*) is remembered per thread and reported as `private` all the same. Direct: the host is resolved and refused when any address is loopback, private,
  link-local, CGNAT, ULA, multicast, reserved, or a 6to4/NAT64 wrap of one (JVM DNS cache 30 s: the
  connect sees the same addresses). Through a proxy: literals and local names (`localhost`, `.local`,
  `.lan`, `.internal`, `.home.arpa`, single labels) only, no lookup (no DNS leak). Refused: error
  `private` → *Failed* / `PrivateAddress` (37), arg the host, no retry. Loopback only with
  `loopbackHosters` (tests).

## Clipboard

Options › ed3k › Hoster › Desktop *Watch the clipboard for hoster links (http/https)*,
`clipboard` (`ed3kHosterClipboard`), **default off**. The GUI's watcher (`MainWindow::onClipboardChanged`,
beside the eD2K one) sends new clipboard text with an http(s) link as `GrabLinks [text, "Clipboard",
false, "", [], ask, clipboard: true]`. Skipped: the text that was there at start or when the switch
went on (JD's "skip on startup"), the same text again, the app's own copies (`Clipboard::setText`).
The core asks the resolver's `match` first (no network): links no plugin takes (any web page) are
dropped quietly. The others are crawled (`expand`).

- Link Grabber off (`ask`): `PushHosterLinks [0, links, {token, grab: true, source, code}]`; only the
  GUI that sent it (token) opens *Copied hoster links* (the container dialog). None found: nothing.
- Link Grabber on: into its list, the GUI does not come forward.

## Published folder links

`Ed3kFolderLinks` (spec hoster.md §4 `SET`, §4.2). Each folder or list link the Link Grabber expands
(list and ask mode, not deep crawls) is remembered with its links in `Config/ed3k/hoster/folders.json`
(256; one never published goes after 90 days). Published while *Publish hoster links* is on and every
link of the folder is either gone at the hoster or delivers a whole file confirmed as for its own
`SAME` record (`Ed3kHosterJoin::linkFiles`), and those files are held. The canonical manifest is shared from
memory; packmule checks it again (`linkExpanded`, `linkSetPublish`).

- Ends when: other links in the folder, a file or link no longer good, links held back, folder gone.
- Every 7 days the folder is expanded again, one at a time. Captcha or login needed: turned down, never
  shown to the user (`setForeignTasksOf`), record kept, tried again a day later.
- Subfolders: the resolver's `dir` (levels below the folder) where JD tells them, else the name alone (§4.2).
  Downloads still land flat in the package folder.
- Not published: links that may carry a login (`linkLooksPrivate`), media with qualities to choose.
- Not tracked: folder links a download finds (`replaceFolder`).

## Links known in ed3k

A `SAME` record (spec hoster.md §4) names the file a link delivers: root and size, no block values. Those come
from an ed3k source. `Entry::claim` keeps what the record (or a folder link's list, below) says.

- **Nobody online has the block values:** the link was read once under the root and nothing could be checked. After
  30 s it is read again without the root (a second download at the hoster); for 1 h no claimed root is used for it.
  The whole file's root is compared with the record: another one → its publishers are ignored (`aliasBan`). If the
  hoster tells a checksum, only once the file has it. The hoster's file has another size: same way.
- **Bytes kept from the link stay:** a record found later does not throw them away, it is compared at the end.
- **Link dead** (or no plugin takes it), after its mirrors: on from ed3k users alone (`Reason::Ed3kOnly`).
- **Looked up again:** unfinished downloads without a root every hour (`relook`, one per 15 s, the longest waiting first;
  not paused ones, plain web links, proxy downloads, links that may carry a login). Found: a dead link goes on in
  ed3k; one that waits with nothing downloaded gets ed3k users while it keeps its turn at the hoster; a running one
  keeps the record for later.
- **Per package or link** (context menu *Find links on ed3k* of the Downloads and Link Grabber lists, only with *Show
  more controls*): Global / On / Off, wins over the switch in both directions. A link at 0 follows its package, a
  package at 0 the switch; links added to a package later follow it. `Item::find` / `packageFind` (1 on, -1 off, 0),
  `.met` / `items.json` `find` / `pkgFind`; the grabber's in `linkgrabber.json` `find`, given to the download before
  its first lookup (`Backend::findNext`, `FindChoice`). IPC: `HosterAction` `[[ids], "find", v]`,
  `[[packageIds], "packageFind", v]`; `SetGrabberFind` (1228) `[packageIds, linkIds, v]`. Set on: asked again soon.
  Folder links are crawled before there is a package: the switch alone decides for them.
- **`findOnEd3k` off:** (and nothing set for the link) none of these lookups, no folder link lookup, and none for files bought from credit proxies (without
  another proof those stay unproven, so not shared). What was found before is not used. Not covered: lookups this
  node does as a proxy for links others ask for.

## Folder links others published

`Ed3kFolderLookup` (spec hoster.md §4 "Searcher, `SET`"). While the Link Grabber expands a link, the
link's `SET` record is searched (after 1.5 s, or at once when it turns out to be a folder; a plain file
link ends it) and up to 3 manifests are fetched. Needs *hoster downloads* and *Find links on ed3k* on, and Kad contacts; not for
links that may carry a login, not for deep crawls.

- **The hoster gave a list:** it wins. Its links that a manifest names too get that file's root (compared by
  canonical link); other files of the manifest are not used, nobody is blamed.
- **It gave none** (folder gone, no plugin, captcha, login, error): the grabber waits for the lookup
  (45 s at most, then 30 s for the manifests) and lists the manifest's files; a file's other links become mirrors.
- The root is used when a link's item finds no `SAME` record (`Ed3kHosterJoin::setKnownFiles`). First block
  from the link fails under it: every publisher of the record is ignored (`aliasBan`), the rest of its list
  forgotten. The item goes on from the link alone, or fails (`NotTheFile`) if only the list named the link.
  Nobody online has the block hashes: as for `SAME` above, a mismatch at the end counts as here.
  A manifest that is not canonical (`folderCheck`): publishers ignored too.
- **Link dead, file known:** the grabber shows it as unknown, not offline, so it is downloaded. The item goes on
  from ed3k users alone (`Reason::Ed3kOnly`), after its mirrors.
- Kept 30 days, 20000 links, in `Config/ed3k/hoster/folders_found.json`.

## Link Grabber

JDownloader's LinkGrabber: links are crawled, checked and edited before they become downloads.
Options › ed3k › Hoster › Link Grabber: *Collect links in the Link Grabber before downloading*
(`linkGrabber`, `ed3kHosterLinkGrabber`, **default off**) and *Open all links in the Link Grabber*
(`grabAll`, `ed3kHosterGrabAll`, **default off**, greyed out without the first). On, the Hoster tab
gets two tabs as the Kad window: **Downloads | Link Grabber (n)** (no tab bar while off).

| Source | Grabber on | + grabAll |
|---|---|---|
| clipboard | list | list |
| folder link found by a download (`replaceFolder`) | its links replace it in Downloads | same |
| folder link in the list uncrawled (Click'n'Load; `LinkCheck::folder`) | crawled, its links replace it in its package | same |
| Click'n'Load, Open DLC / drop / desktop | dialog | list (`container.grabbed`, GUI shows the tab; CNL raises the window) |
| container dropped onto the Link Grabber tab | list (`grab` field 2, no dialog) | list |
| Add Links..., Ctrl+V, Paste links | add at once | list (the grabber's Add Links dialog) |
| search results (web rows' Download, mirrors) | add at once | add at once, always |

Core: `Ed3kLinkGrabber`, one per daemon, created with the join (DaemonApp), saved to
`Config/ed3k/hoster/linkgrabber.json` (2 s after a change and at exit; nothing written while empty
and no file). Running crawls are not saved; a check running at exit loads as unknown.

- `grab(text)`: `Ed3kHosterJoin::linksIn` URLs (≤1 MiB text, ≤1000 queued), at most 3 `expand` tasks
  at once; waits while the resolver is not available (asks for plugins). Links already in the list
  are not crawled again. `deep`: `expandDeep` (see below).
- `add(links)`: a URL in the list is skipped; a URL that is a hoster download already gets `dupe`
  (*Already in downloads*, never started). Then `Ed3kHosterJoin::checkLinks` (the links dialog's
  check, 30 min cache: a start soon after reuses it) fills status, name, size.
- Packages: the link's own (container, CNL), else the one given (Add Links, folder name), else from
  the file name: archive volumes of one set share one (`.partN.rar`, `.rNN`/`.zNN`, `.7z.001`,
  `.NNN`), else the name without extension. Same name (any case) = same package; passwords merge.
  Files of one crawled link that differ only by a last ` (…)`/` […]` tag share the name without it
  (`Title (1080p).mp4` + `Title (English).srt` → `Title`), as JD packages one media link.
  A link without a name (crawler gave none) moves to its name's package once checked.
- Edits: rename package, set passwords (replace), *Download to...* (`setDestDir`: a package, or single
  files: these, with the other volumes of their archives, go to a package of the same name with that
  folder), enable/disable links (check box), merge into a new
  package (several packages selected: *Merge Packages...*, name picked from theirs or typed), split by hoster (`<name> (<host>)`), remove links/packages, remove offline / disabled /
  dupes, check again, stop crawling, clear (`all`).
- Start (`confirm`): per package the enabled links that are not offline (unless asked) and not dupes
  → `addMirrored(files, package, 0, passwords)`; they leave the list.
- IPC (1210-1218, `Ed3kHosterBridge`, block grown in `Ed3kBridge::isEd3kRequest`): `GetLinkGrabber`,
  `GrabLinks`, `EditGrabberPackages`, `SetGrabberLinksEnabled`, `MoveGrabberLinks` (also split),
  `RemoveGrabberLinks` (ids or cleanup mode), `RecheckGrabberLinks`, `ConfirmGrabberLinks`,
  `AbortGrabberCrawls`; push `PushLinkGrabber` (1190, coalesced 200 ms: changed packages/links,
  removed ids, crawling count; `all` = whole list). Status map `hoster`: `clipboard`,
  `linkGrabber`, `grabAll`, `deepCrawl`; a change of the three switches pushes the status.
- GUI: `LinkGrabberPanel` (tab of `HosterPanel`): package rows *name (n)* with size, hosters and
  online/offline counts, link rows with check box, size, hoster, status dot, URL; *Download folder* column (hidden by default). Enter = start
  selection, Del, F2 = rename, Ctrl+C/V; *Start All*, *Clear* in the sidebar
  (`ActionSidebar`; every Hoster tab has one, as Transfers, Torrents and Usenet).

Deep crawl (*Add Links › Deep crawl*): the sidecar's `expand` with `deep: true` runs
`LinkCrawler.crawl(url, null, true)`: a page no plugin takes is loaded and every link on it is
distributed; only links with a (non-generic) host plugin come back, plus direct file links while
`genericHttp` is on. The sidecar's `hello` says
`deep: true`; protocol stays 2 (an older sidecar ignores the field and crawls plainly; its hello
lacks it, so the GUI hides the box: `Ed3kResolver::canDeepCrawl`).

## Media variants (YouTube qualities, #344)

JD's YouTube crawler (`TbCmV2`) turns a watch link into one link per file (video, audio, thumbnail,
description, subtitles as configured), each with a list of variants (qualities). Its links are
`youtubev2://<id>/<md5>` with the variant only in link properties: `linksIn` (http/https only)
dropped them, the folder dialog added nothing.

- Sidecar (`Variants.java`, `describe`): `url` = the pattern if http(s), else the plugin's content
  URL (`watch?v=<id>#variant=<base64>`; the crawler turns it back into that variant, JD's own
  re-add path). Per link `variants: [{url, name, file, height}]` + `variant` (JD's pick), each URL
  from a copy of the link with `setActiveVariantByLink`; no list when a plugin keeps no variant in
  its URL. `package` = the crawled link's package (video or playlist title).
- Core default = HD (`hdVariant`, Ed3kResolver.h): best video ≤ 1080 lines (first of a height: JD
  lists the better codec first), else the smallest above; no video (audio, image): JD's pick.
  `Ed3kJdResolver::parseEvent` sets `url`/`name` to it, so every consumer gets HD.
- Added directly to the downloads: `replaceFolder` adds every link at once,
  HD, no dialog (as any folder link); package: the
  folder item's, else JD's title.
- Link Grabber: links keep `variants`/`variant` (saved in linkgrabber.json); column *Quality*,
  double-click or context menu *Quality* picks one; IPC `SetGrabberLinkVariant` (1226, [linkIds,
  name]) switches every selected link that has that name, rechecks it.
- Download: `OpenTask` gives the candidate a `RouteSelector` (delegates to the global
  AddressGuard route). YouTube sets its browser proxy from the thread (`br.getThreadProxy()`);
  without one DASH failed with an NPE in `downloadDashStream`. Needs a resolver.zip publish.

## Extraction and sharing

- Done file not an archive (or extraction off): moves to `<incoming>[/<package>]/`.
- Archive (`UsenetUnpacker::isArchiveVolume`: rar, partNN.rar, r00, zip, 7z, tar, .001) with
  `extract` on: waits in `<temp>/hoster-archives/<package or _>/`, never in incoming. Reason
  `UnpackWaiting` until no item of the same package with the same set key (name without volume
  suffix) is still on its way; then one set at a time (`Ed3kHosterUnpack`, worker thread):
  extracted into `.unpack/` beside the archives, moved into `<incoming>[/<package>]/` (archive
  folders kept, taken names get ` (n)`) under the `.usenetpart` suffix the share scan skips.
  `Unpacking` (arg %), then `Unpacked` (arg = folder; *Open folder* opens it), `UnpackFailed`
  (headless set, broken archive) or `UnpackPassword`; *Retry* runs a failed one again.
  Sets of one package are independent: each goes as soon as its own parts are there.
- Temp dirs still scanned: a `.met` listed, unread and in no index (`pending.json`) may be a volume
  of any set. On a local or external disk: all sets wait (read soon). On a network/cloud mount
  (`onNetworkVolume`): only archives on such a mount wait; a set elsewhere without a gap in its
  numbers goes on, and a failure then counts only when tried again after the scan.
- `pending.json` `unlisted` {key: since ms}: known `.met` files a listing lacked (a cloud mount lists
  only a part at times) stay in the index 30 days; no package waits for them meanwhile.
- A volume marked failed becomes `Unpacked` only when proven part of an extracted set: same package,
  folder and set key, no other set named by its link's ed3k record, and either the unpack read it or
  (once per start, `confirmFailed`) every entry of the archive's listing is in the folder with its size.
- Menu *Extract* (`HosterAction [[id], "extract", overwrite]`, `extract()`): now, also with `extract`
  off (the archive stays where it is) or during a scan. Enabled for a complete package, for a complete
  set of a package with several, for a complete one-part archive without a package. Extracted before:
  asks, then replaces files of the same name.
- Passwords: the empty one, then the package's (`Item::passwords` of the set's items, typed ones
  first, then a container's). None opens it → `UnpackPassword`; the GUI asks at once (*Set
  Password…*, one dialog per package, else per folder; rows loaded that way are not asked, the
  menu covers them). `HosterAction [id, "password", pw]` → `setArchivePassword`: prepended to
  every item of the package (no package: complete items in the same folder), those waiting go
  back to `UnpackWaiting`. A wrong one ends as `UnpackPassword` again and asks again.
- `deleteArchives` on: the set's volumes go after a good unpack; off: they stay in Temp.
- Extraction switched off: waiting and failed archives move to incoming as they are.
- An interrupted unpack (`Unpacking` in items.json) runs again at the next start.
- Disk unplugged (`Item::missing` = the folder not available, IPC `missing`, not saved): looked up
  at start and every 30 s on a worker, one stat per folder (`checkStorage`). The GUI shows *Files
  missing* instead of 100 %; waiting archives are not given up, removed items keep their links.
  Back: temp dirs scanned again, failed unfinished items begin again, unpacks go on. A single file
  moved away while its folder is there is not "missing".
- Hoster uploads with the source or staging disk unplugged (`UploadJob::missing`): the job waits and
  goes on by itself, not failed or packed again. Links of a finished job are withdrawn only when the
  file left the share with its disk there, seen twice in a row.
- Sharing: every file that lands in incoming goes through `setPublishedHook` → daemon
  `addFileInSharedLocation`, else `addSingleSharedFile`. Incoming is always shared with its
  subfolders (#124, no setting since #163), so a package subfolder is shared with incoming.
  Ed3kShared serves eD2K's list on ed3k.
- ed3k at once: each file of a package is on ed3k the moment it is whole, like a torrent's
  member at 100 %, not after eD2K's hash pass (on a busy disk hours later). `LinkRootless`
  carries the block values the core hashed from the stream (`ed3k_ev_link.data`); a link under
  a known root keeps those of its download (`onDownloadHashes`). `shareDone()` opens the root
  (`shareMember`, read from the item's file) and publishes it; once eD2K hashed the file,
  Ed3kShared opens it too and `releaseShare()` lets go (as Ed3kDownloads). Not for archives
  (only what they hold), not proven proxy buys, not with `shareFiles` off (off closes them).
  Not kept over a restart: eD2K's list takes it then.
- `ed3kHosterShareFiles` (YAML `ed3k: hoster: shareFiles`, default on; Options → Hoster):
  off shares nothing that landed. The daemon remembers every landed file either way in
  `Config/ed3k/hoster/landed.txt` (`LandedFiles`, cap 200,000), and while off they are
  `setNeverShared` for eD2K, Kad and ed3k, also inside incoming. Off drops them at once, on
  again runs `SharedFileList::reload()` (#177). The list loads at core start whether hosters
  or ed3k are on or not: with them off landed files stay shared as the setting says.
- The app's IP filter is not applied to hosters: links are HTTP to the hoster's servers, not
  peers. ed3k peers of a verified link are filtered at the node's socket.
- Kept archives in Temp are not shared, so a hoster root of an archive is not served to ed3k peers.
- Only chosen entries: an item's `keptEntries` (items.json `entries`, `{first volume name: [path]}`,
  from `AddHosterLinks` field 5) become `HosterUnpackJob::onlyEntries`; the set writes only those.

## Archive contents (ed3k spec `hoster.md` §6.1)

- One read: the unpack's own read feeds a contents tap (`archive/ArchiveContentsHook.h`) that hashes
  the first volume and every entry (unchosen ones too) as they pass; after a good unpack
  `Ed3kHosterUnpack::run` commits it, and the daemon publishes the canonical contents manifest and
  the `b3` `SET` record under the first volume's root. Usenet the same in `UsenetPostProcessor`
  (direct unpack after the PAR2 verify); torrents in `Ed3kTorrentJoin`'s verify read of a complete
  set. Encrypted RAR/7z: 7-Zip/unrar streams the members out, hashed on the way. Pref
  `ed3kArchiveContents` (`ed3k: archiveContents`, default on).
- Lookup (IPC 745): a web row's links → `url` SAME → first volume root → `b3` SET → manifest.
  Shown in the links dialog's Archive tab and the Hoster menu's *Archive Contents...*.
- *Download Checked from ed3k* (IPC 746): entries by root into `incoming/<release>/<path>`.
  *Download Archive, Extract Checked*: the checked links with `entries` (and the record's password).
- A queued package: *Archive Contents...* › *Extract Only Checked* (IPC 747) until its unpack starts.

## Link checks of a links dialog

`WebLinksDialog` sends `CheckHosterLinks` with every link when it opens, while hosters are `enabled`
and `checkSearchLinks` is on (else no Status/Account column). Status: green dot online, red offline, grey unknown; Account:
"Premium account" with a gold star, or "Account" (shown once one link has a login). Download never waits: unchecked links count as
online and are checked by the item as before.

The check goes where an item's own goes, through the core: `match` (the plugin host, for the
account), `linkAddRootless`, `linkAsk(CHECK)`, answered in `onResolve` with the hoster's account.
`LinkChecked` = online; `LinkEnded` `GONE`/`SIZE_MISMATCH`/`CORRUPT`/`BAD_SOURCE` = offline; else, a
wait, no plugin or 60 s without an answer = unknown. Puzzles are skipped. At most `checkMaxParallel` (30) at once and
`checkMaxPerHost` (5) at one hoster, its domains counted as one; a link that waits for a slot or a
busy hoster over 2 min is unknown.

The resolver runs 2 checks per plugin at once (`CheckGate`). Links the user added, retried or checks
here go first (`checkFirst`, `"first":true` in the `check` request), also in the core's own queue;
rechecks and items picked up after a start, maybe hundreds, wait behind them.

- The result and the core's link are kept 30 min: Download soon after starts from the link the
  core already judged. A dead one is refused at once (*Gone*, then the next mirror), no second check.
- An item's current link is never checked beside it: its state answers (downloading or complete
  online, gone offline, else unknown).
- Download while a check runs: the item takes the link over and goes on from that check.

## Resume

A stream that breaks goes on from where it stood instead of starting over:

- **Rootless** (§4.1): the core keeps its hash and asks to open at the bytes it took
  (`LinkResolve.offset`). **Rooted**: the join asks from the first block not held from 0, also
  after a restart (the .met keeps the verified blocks as `have` runs).
- The join copies the first `offset` bytes of the item's file into the task's `data.part` (a
  clone where the file system can), and the sidecar opens with `have`. JD resumes from its part
  file (`chunksProgress`); the real bytes are there because JD checks the file's hash at the end.
- The sidecar tells where the new bytes start once JD decided (`progress`/`done` field `from`):
  `have` when the hoster resumed, `0` when it could not; the join answers `OPENED from` and feeds
  from there. Below 1 MiB it starts over (cheaper than the copy).
- The sidecar runs JD outside its updater install, which AppWorkUtils takes for an IDE: it sets
  `DebugMode.TRUE_IN_IDE_ELSE_FALSE = false` first, else JD picks `HTTPDownloader`, which ignores
  `chunksProgress`. It also forces `Application.IS_JARED` false: in jar mode `PluginClassLoader`
  wants `bcprov` under `ROOT/libs` (the updater layout) and fails BouncyCastle classes.
- Puzzle images JD saved (`jd/captchas/`) are deleted when the sidecar starts; it stops after
  5 min idle, so they don't pile up.
- A rootless item goes on after a pause or a move (the core keeps its hash state) and after a
  restart (`<part>.hash`, else the bytes kept are hashed again). The core hashes ahead of the
  writes: its state is cut to the 256 KiB blocks written (`linkCheckpoint(link, max)`), so a
  pause or a stop loses less than one block of what was written. A stop saves it to
  `<part>.hash` at once, without `hashSaveDelay`. After a crash `wholeAt` counts, in 20 MiB
  steps; `<part>.hash` may be further on. Below 1 MiB it starts over.

## Links of peers and sharing links

- Links peers name (`FileStatus.links`) are kept for roots the join downloads when "Use hoster
  links that other ed3k nodes name" is on. When the item's own link cannot deliver (gone, needs
  the user, no plugin, its hoster busy with another stream, a wait over 5 minutes) a peer's link
  is opened instead, verified block by block under the root; one that fails is not tried again
  for the item. The core reports each result to the peer that named the link.
- **Vouched links** (`LinkVouched`): the item's own link (rooted: first block verified under the
  root; rootless: whole file gave the root) and a peer's link a block from verified. Kept per
  item in `items.json` `links` [{url, checkedAt, offline}], own first. Any downloader does this,
  wherever the link came from (search row, paste): its own node key signs the record, so a link
  stays findable when its first publisher leaves (alias.md: ≤3 publishers per root and name).
- **Published** (`publishShared`) while "Publish hoster links" is on, for live links (not offline,
  checked within `recheckHours`, or unknown at their recheck): `ALIAS` record each (first 4),
  `linkShare(root, urls)` → `SOURCE` record (first 3) and downloaders that set `LINKS` (first 8).
  `publishAlias` refused as `State` (root not shared yet: hashing after completion or a start) is
  tried each tick for 2 h. A start publishes again what was out before.
- **Recheck** (`recheckHours`, default 72): a complete item's link past it is checked through the
  same probe queue and limits as a links dialog's (`checkMaxParallel`, `checkMaxPerHost`), before
  it goes out again; at a start stale links wait for it. Online: published, `checkedAt` moves.
  Offline: withdrawn, the item says *link offline* (`Reason::LinkOffline`), asked again after the
  next interval. Unknown (hosters off, no resolver, puzzle, timeout): kept, asked again in
  min(6 h, interval).
- **Dead-link reports** (`reportRecheckHours`, default 6): downloaders' `HttpResult`s for a link
  handed out (`event::HttpResults`, by `url_id` = `ed3k_link_url_id`) that say `GONE`,
  `SIZE_MISMATCH` or `CORRUPT`, from downloaders in 3 sites (`HttpResults.site`: IPv4 /24, IPv6 /48, as the core counts;
  none on a virtual connection: not counted), check it at once, at most once
  per `reportRecheckHours` since its last check (`max(checkedAt, reportCheckAt)`, saved). The core
  stops handing it out after 3 sites by itself; the check decides: offline withdraws as above,
  online re-shares it (the core's report count starts over). Reports never withdraw by themselves.
- **Withdraw** (offline, held back, item removed): Kad has no delete. `unpublishAlias` stops the
  22 h refresh; stored copies run out within 24 h. `linkShare(root, {})` stops handing it out at
  once, the next `SOURCE` store (≤4 h) goes without it, other copies run out within 5 h. Other
  publishers' records are theirs; each rechecks its own.

## Settings (`preferences.yml`, `ed3k: hoster:`)

| Key | IPC | Default | |
|---|---|---|---|
| `enabled` | `ed3kHosterEnabled` | on | the user's switch (§3); needs `ed3k.enabled` (also on by default) |
| `java` | `ed3kHosterJava` | empty | path of `java`; empty = find one |
| `autoJava` | `ed3kHosterAutoJava` | on | download Temurin when none is found |
| `maxStreams` | `ed3kHosterMaxStreams` | 8 | 1-16 over all hosters (JDownloader also runs 8); per hoster 1 without an account or with a free one, with a premium one JD's limit for that account (`getMaxSimultanDownload`, from the account check), capped by this; configs from before v7 with the old default 2 are raised once |
| `maxPerHoster` | `ed3kHosterMaxPerHoster` | 0 | 0 = off (only `maxStreams`); 1-16: downloads at once per hoster, so others start too (JD's "max downloads per host", off there too); running downloads go on when lowered |
| `downloadRateShare` | `ed3kHosterDownloadRateShare` | 25 | 1-99 %: share of the download limit kept for hoster downloads while eD2K/ed3k, Usenet and BitTorrent download too (see "Download speed") |
| `downloadMaxRate` | `ed3kHosterDownloadMaxRate` | 0 | KiB/s: cap of all hoster downloads together on top of the share; 0 = none |
| `puzzles` | `ed3kHosterPuzzles` | on | show image puzzles |
| `genericHttp` | `ed3kHosterGenericHttp` | on | plain http(s) links no plugin takes go to DirectHTTP (see "Plain web links") |
| `publishLinks` | `ed3kHosterPublishLinks` | **on** | §4.1: vouched links get an `ALIAS` record and are handed out; switching on asks first. Off = holding links back; on is the `hoster.md` §4.1 default |
| `fromPeers` | `ed3kHosterFromPeers` | on | use links peers name |
| `findOnEd3k` | `ed3kHosterFindOnEd3k` | on | *Find links on ed3k* (Downloads and Link Grabber tab): look links, their checksums and folder links up in Kad (see "Links known in ed3k") |
| `checkSearchLinks` | `ed3kHosterCheckSearchLinks` | on | a web search row's links dialog checks its links |
| `extract` | `ed3kHosterExtract` | on | unpack archives into `<incoming>/<package>/`, archives stay in Temp |
| `deleteArchives` | `ed3kHosterDeleteArchives` | off | delete archives after a good unpack; greyed out while `extract` is off |
| `clipboard` | `ed3kHosterClipboard` | off | the GUI watches the clipboard for hoster links (see "Clipboard") |
| `linkGrabber` | `ed3kHosterLinkGrabber` | off | the Link Grabber tab; copied and folder links go there |
| `grabAll` | `ed3kHosterGrabAll` | off | Click'n'Load, Add Links and containers go there too; search results never |
| `addDir` | — (YAML only) | empty | Hoster tab Add Links *Download to*, last given (`AddHosterLinks` field 8 remember); adds without the dialog (paste, search rows, Click'n'Load, containers, web UI, folder links) land there too; empty = incoming |
| `grabberAddDir` | — (YAML only) | empty | the Link Grabber's (`GrabLinks` field 9): new packages without a folder take it, a package without one gets it at Start Downloads |
| `checkMaxParallel` | — (YAML only) | 30 | 1-256: those checks at once |
| `checkMaxPerHost` | — (YAML only) | 5 | 1-64: of them at one hoster |
| `recheckHours` | — (YAML only) | 72 | 0-8760: a published link is checked again after this; 0 = never |
| `reportRecheckHours` | — (YAML only) | 6 | 0-8760: 3 dead-link reports check a published link at once, at most this often; 0 = reports never check |
| `accountCheckHours` | — (YAML only) | 3 | 0-8760: logins of hosters with active downloads (and multi-hosters taking them) checked again for traffic left; 0 = only on start and when changed |
| `maxItems` | — (YAML only) | 50000 | 1000-1000000: hoster items at most (one per link, finished ones too); links past it are refused with an error line in the Hoster log, `.met` files past it are not loaded |
| `maxSharedLinkFiles` | — (YAML only) | 20000 | 1000-1000000: finished files whose links are handed out (`linkShare`) at most, further ones wait for room; read when the ed3k node starts |
| `writeBacklogMB` | — (YAML only) | 64 | 0-4096 MiB: downloaded data waiting in memory for one drive, all hoster downloads to it together; past it only the copy from the resolver's file into the part file waits until the drive caught up, those to other drives go on; the hoster's connection stays open and is never restarted for it (no traffic billed twice). 32 MiB per file at most either way; 0 = only that one |
| `hashSaveDelay` | — (YAML only) | 60 | 0-86400 s: a rootless download's hash state is saved to `<part>.hash` once its bytes are this old (a power loss can drop bytes written just now), at a normal stop at once; a restart goes on from it instead of hashing the part file again; 0 = never saved |
| `autoUpdate` | `ed3kHosterAutoUpdate` | on | fetch newer resolver plugins (see "Plugin updates"); Options › ed3k › Hoster, Java runtime group |
| `autoUpdateHours` | — (YAML only) | 24 | 1-8760: manifest check interval |
| `sharedPluginDir` | — (YAML only) | empty | resolver plugins, their updates and the Java runtime once for several instances (see "Shared plugins" below); relative = to the config folder; empty = per instance |
| `accounts` | `ed3kHosterAccounts` | empty | `{host, user, passwordEncrypted, uploadKeyEncrypted?, chunkedUpload?}` (chunkedUpload: upload in pieces where lockerup's host says `chunked`, off by default); IPC never carries a password or upload key out (`hasUploadKey`; `uploadKey` in, absent = keep, empty = clear) |
| `solversEnabled` | `ed3kHosterSolversEnabled` | on | puzzles go to the solver services below first |
| `solvers` | `ed3kHosterSolvers` | empty | captcha solver services, `{host, user, passwordEncrypted}`; user empty for key-only ones (key = password). Same password rule as `accounts` |

Network interface (Connection › bind address): core-side hoster HTTP (`Ed3kHttp`) pins each socket like
eD2K. The sidecar cannot pin: op `setBind {address}` (hello `bind: true`) makes JD connect direct from
`BindAddress::sourceAddress()` (literal, else the interface's IPv4, else its IPv6; `127.0.0.1` while
blocked). Sent at start and on every interface change. A proxy wins over it. Older sidecars answer
"unknown op" and stay on the default route. Tool downloads (Java, ffmpeg, plugins) go through
`GuardedNetworkAccessManager`: the proxy, else the bound interface, else direct.

Skip the pin (opt-in, default off): `hoster.direct` (`ed3kHosterDirect`, Options › Hoster) sends the
sidecar an empty `setBind` (downloads, checks, logins leave by the default route like JD);
`hoster.upload.direct` (`ed3kHosterUploadDirect`, Hoster uploads page) does the same for lockerup (no
PinnedRelay, no source address). Proxy still wins. Why: measured 2026-12-08 over a WireGuard VPN with
~200 ms to the k2s CDN: 0.63 MB/s per connection vs 10.2 MB/s direct. `DaemonApp::hosterBind()`.
Core-side `Ed3kHttp` (generic/ws fetches) stays pinned.

Plain http uploads: `hoster.upload.plainHttp` (`ed3kHosterUploadPlainHttp`, YAML only for now, default
on) lets lockerup send a file to an `http://` server a hoster names (k2s: `http://…:8000`); off = https
only. Local and LAN addresses stay refused, as does a redirect from https to http.

## Download speed

Hoster downloads come last on the download line: eD2K (with ed3k) > Usenet > BitTorrent > hosters.
`BandwidthCoordinator` (2 ticks/s) splits the hoster side against the other three together
(`planDownload` with `hosterSharePercent`, same pair split as hoster uploads): `downloadRateShare` is a
floor while all are busy, idle line is borrowed. With no download limit, the line is
`downloadSplitCapacity` only while two or more compete, else unlimited. `downloadMaxRate` caps on top.
Demand: an open of the user's running (`Ed3kHosterJoin::anyOpenRunning`) or a proxy fetch
(`Ed3kProxy::fetching`); rate from `hosterBytes + proxyFetchedBytes`.

The result goes to the sidecar as op `rate {bps}` (hello `rate: true`; 0 = none), only on change and
again at each sidecar start. `DownloadRate` splits it over every HTTP connection of all open tasks,
every 2 s (JD's throttle grants a second's worth at once; shorter rounds read throttled connections as
idle): a connection using under half its share keeps what it used plus room, the rest goes to the
others; OpenTask writes the share every 10 ms (JD's own speed manager writes 0 every 2 s), the tighter
of it and a proxy piece's byte limit. Older sidecars answer "unknown op" and download unlimited.
Not throttled: muxed downloads ffmpeg fetches itself (HLS/DASH); the first ~10 ms of a new connection.
Measured 2026-12-21 on loopback: limit 2 MiB/s → 2047 KiB/s, 512 KiB/s → 529 KiB/s.

## Captcha solvers

Options › ed3k › Hoster has two tabs, like Usenet: *General* and *Captcha solvers*. The solver tab
lists JD's paid solver plugins (`PluginForCaptchaSolver*`): 2Captcha, Anti-Captcha, CapMonster Cloud,
AZcaptcha, Captchas.io, 9kw (API key only), DeathByCaptcha and ImageTyperz (user + password, or the
password alone as API token), EndCaptcha and CheapCaptcha (user + password).

- The daemon puts the enabled accounts with a password into `JdResolverConfig::solvers`. The resolver
  sends them as `solverAccounts` after every sidecar start (the sidecar clears JD's saved ones; it also
  stops when idle) and at once when they change while it runs. Its answer stays in
  `Ed3kResolver::solverStates()` and goes to the GUI in the ed3k status (`hoster.solvers[{host, valid,
  balance, currency, code}]`, no passwords).
- JD hands a puzzle to its valid solver accounts before the user's puzzle window
  (`UseAvailableCaptchaSolverAccounts`).
- *Check* reuses `CheckHosterAccount`: `accountCheck` on a solver host answers `balance`/`currency` too,
  shown as *Credit: 9.84 USD* / *No credit (…)*. A key-only row is checked with the user `apikey`.
- **Any image over IPC**: `SolveCaptcha` (1271) `[image bytes, type ("" = IMAGE), solver domain ("" = any, "local"), length (0 = any)]`
  → `[ok, {text, solver}]` once a solver answered, else `{error}` (`off`, `unavailable`, `bad`, `noSolver`,
  `unsolved`, `busy`: 8 at once). `Ed3kHosterBridge` → `Ed3kResolver::solveTest` with the image. For other
  captchas than hosters', e.g. eD2K chat captchas (`PushChatCaptcha`).
  - An own image drops JD's test defaults (6 chars, case sensitive: other lengths came back `unsolved`)
    and gets its extension from the magic bytes (solvers send the mime type by it).
  - A `solveTest` asked while the sidecar still checks its accounts (just started) waits for that
    check (`Ed3kJdResolver::holdForSolvers`): before, it found no solver.
  - Build option `EMULE_LOCAL_OCR` (off by default and in CI; `.env` line `EMULE_LOCAL_OCR=1`):
    `LocalCaptchaOcr`, ddddocr's `common_old.onnx` (MIT) on ONNX Runtime. With no solver named it is
    tried first (free, ~10 ms, `solver: "local"`), the accounts only if it read nothing; `"local"` asks
    it only. Exact-length decoding (`length`, 4 for the chat captcha sizes 86×32 / 104×48).
    Test: `tst_LocalCaptchaOcr` (MFC generator rebuilt with Qt), `tst_ChatCaptcha` (own challenges).
- Live tests: `tst_HosterSolvers` (`EMULE_HOSTER_LIVE=1`, keys `EMULE_CAPTCHA_*` in `.env`).

## Java

Probe order: the pref, `Config/ed3k/java/jre`, `$JAVA_HOME`, macOS `java_home -v 17+`, `java` on
`PATH`, the usual install folders. A candidate must be Java 17+ and of the daemon's CPU
architecture. None found and `autoJava` on: Eclipse Temurin 21 JRE from `api.adoptium.net`,
through the Proxy page's proxy, SHA-256 checked, unpacked with the system `tar`.

Only while hoster downloads are switched on (`Ed3kJavaRuntime::setAllowed`): nothing is fetched
before, the "Download Java" button is off and the IPC request refused; switching off stops a
running download and removes its files.

## ffmpeg

JD's HLS/DASH plugins need ffmpeg and ffprobe; without them (and without JD's updater, which the
resolver lacks) JD skips the link with `FFMPEG_MISSING`. `Ed3kFfmpegTool` probes
`Config/ed3k/ffmpeg`, the application folder, `PATH`, then the usual folders (macOS
`/opt/homebrew/bin`, `/usr/local/bin`: Finder gives apps no shell PATH; Windows winget links,
scoop, chocolatey). Both from one folder. The paths go to the sidecar as `-Demuleqt.ffmpeg/ffprobe`,
which sets JD's `FFmpegSetup.binaryPath/binaryPathProbe`.

None found: an open task that hits `FFMPEG_MISSING` sends `needTools` (id 0, once for all
waiting tasks), shows status `ffmpeg` and waits up to 30 min. The daemon looks again, else fetches
this platform's zip of the manifest's `ffmpeg` entry (SHA-256 + size checked), unpacks it
in-process, runs `ffmpeg -version` and answers `setTools {ffmpeg, ffprobe}`; the task runs the
plugin once more. A failure answers `setTools {error}`, is logged as a hoster warning, ends the
task with code `ffmpeg` (retried after 30 min) and blocks a new fetch for 10 min. Zips and
manifest entry: `scripts/publish-ffmpeg.sh`, `docs/ffmpeg-tools.local.md`.

## Building the resolver

```sh
scripts/build-hoster-resolver.sh [<dir with JDownloader, AppWorkUtils, JDBrowser, MyJDownloaderClient>]
# Windows: scripts\build-hoster-resolver.ps1 -JdDir <dir>
```

Default source dir: `$JD_DIR` or `/Volumes/MySSD/Coding/Java` (SVN checkouts). Needs a JDK 17+.
Output: `build/hoster-resolver/resolver.zip` (about 33 MB). Layout of `resolver/`:

| Path | What |
|---|---|
| `Core.jar` | JD core, AppWork, the driver, translations/json defaults (~9.7k classes, 13 MB) |
| `jd/plugins/{hoster,decrypter}/` | plugins, loose: JD's scanners list the folder beside the jar holding `jd.SecondLevelLaunch` (2.3k files, 20 MB) |
| `libs/` | 15 jars a headless JD loads (15 MB) |
| `revision.txt`, `api.txt`, `LICENSE` | JD SVN revision, sidecar protocol (`ResolverMain.PROTOCOL`, from the source by the build script), GPL |

Classpath: `Core.jar`, the `resolver/` dir (for the loose plugins), `libs/*`. Left out of `libs/`
besides JD's GUI/desktop jars: `cling-*` + `seamless-http/xml` (UPnP reconnect, MyJD direct
server), `jsvg` (icons), `jna_platform.jar` (same file as `jna-platform.jar`). `seamless-util` stays
(archive.org plugin, image puzzles); `miglayout`, `image4j`, `Filters` stay because plugin and
puzzle classes link them. GUI classes stay in `Core.jar`: plugins link them. The bundle scripts copy it next to the daemon (macOS:
`Contents/Resources`); `emulecored` unpacks it into `Config/ed3k/resolver/plugins` when it changed and
hoster downloads are on. Switched off, the unpacked plugins are removed again (48 MB, 2.4k files;
89 MB and 12k files before Core.jar, #88). `EMULE_RESOLVER_ZIP` points at another zip.

Shared plugins (`sharedPluginDir`, YAML only; #88, many instances on one host): JD never writes
into the unpacked plugins (its cfg, tmp, logs, captchas go to `-DROOT` = `Config/ed3k/resolver/jd`,
still per instance), so one copy serves all. Layout `<sharedPluginDir>/<12 hex of zip SHA-1>/resolver/`
+ `.lastused`: one folder per zip content, so mixed app versions don't unpack over each other.
Install under `.install.lock` (QLockFile, wait ≤3 min): the first instance unpacks, the others take
it; an installed version is used without the lock (read-only share works). Pruned on install:
`*.tmp` left-overs and versions whose `.lastused` (touched at each sidecar start) is >30 days old;
an instance whose version went is unpacked again at its next start. Switching off leaves the shared
copy; switching to shared removes the instance's own `plugins/`.

With the shared folder (#155) the rest goes there too:
- `update/`: the plugin updater's zips and `update.json`, one folder for all instances. One fetches
  at a time (`update/.fetch.lock`, freed only when its holder dies); the others wait (30 s retries)
  and take its zip from `update.json`. Every hourly tick reads `update.json` again, so another
  instance's check counts and its new zip is swapped in. The instance's own
  `Config/ed3k/resolver/update` is copied along (when newer) and removed.
- `java/jre`: the downloaded Java runtime. Probed before the instance's own copy; one instance
  fetches it (`java/.install.lock`), the others wait and probe what it installed. An instance's
  own runtime is moved into an empty shared folder, or removed once the shared one runs.
- Version choice without a zip, and whenever installing a zip fails: the unpacked version of this
  daemon's api (`api.txt`; none told counts as ours) with the highest revision, then last used.
  Mixed app versions never run each other's plugins, and a failed unpack never leaves the
  resolver without plugins.
- Read-only folder (filled by an admin, e.g. root-owned under `/opt`): its plugins are used as
  they are, plugin updates are off, `.lastused` and pruning are skipped; logged once. Read-only
  and holding no plugins: per instance, as if unset. Java is still probed there; a fetch then
  goes to the instance's own `Config/ed3k/java/jre`.
- Layout for an admin to fill: `<dir>/<any 12 hex>/resolver/` = the zip's `resolver/` folder,
  `<dir>/java/jre/bin/java` = any Java 17+.

Compile-time switch: CMake `-DEMULE_HOSTER_JD=OFF`, qmake `CONFIG+=no_emule_hoster_jd`, MSBuild
`/p:EmuleHosterJd=false`. Off: no resolver, no Java lookup, no Hoster tab; ed3k still stores, passes
on and looks up links and answers `NO_RESOLVER`.

The Hoster tab shows only while ed3k is on (`ed3k: enabled`); the Torrents tab likewise follows
`bittorrent: enabled`. The **Hoster Verbose** log tab holds `emule.hoster` debug lines while hoster
downloads are on and `hosterVerboseLog` is set (Options › Extended › Verbose): the resolver's start,
connect and auth, each request (`-> op task host`, never url path, account or proxy credentials)
and each event (`<- task id ev: fields`, progress once in 10 s per task). Off: dropped.

### Plugin updates

Hosters change their pages weekly; a zip frozen at release time rots. `Ed3kResolverUpdater`
(daemon, on while `autoUpdate` and hoster downloads are on).

**No zip at all** (release bundles ship none now): nothing is fetched at start. The first hoster
link that finds no plugins (`Ed3kHosterJoin::begin` → `Ed3kResolver::wantPlugins` →
`Ed3kJdResolver::pluginsNeeded`) makes the daemon call `Ed3kResolverUpdater::fetchFirst()`, also
with `autoUpdate` off. The link waits as "no resolver" with "Downloading resolver plugins"; the zip
is unpacked on a worker thread, then waiting links start (`retryNotReady`). A failed try is
repeated by the next link after 10 min at the earliest. Scheduled checks only run once a zip is there.

Scheduled checks:

- Every `autoUpdateHours` (default 24; hourly tick, 6 h back-off after a failure) it reads
  `hosterResolver` of `emuleqt-version.json`: `{url, sha256, size, jdRevision, api}`.
- Taken only when `api` = `Ed3kJdResolver::kProtocol` (no `api`: never), `jdRevision` is newer than
  the bundled zip's and the last fetched one's, the URL is https and the size ≤ 256 MB.
- Fetched to `Config/ed3k/resolver/update/resolver-r<rev>.zip` (`HttpStreamDownload`: size + SHA-256,
  through the user's proxy), then the zip's own `api.txt`, `revision.txt` and layout must match, else
  it is deleted. `update.json` keeps the last check and the fetched zip. One older zip is kept (the
  resolver may still run from it), others are removed.
- The daemon uses the fetched zip while it is newer than the bundled one; an app update that
  ships a newer zip deletes the fetched one. After a `PROTOCOL` bump the old fetched zip is ignored.
- **Hand-over**: a new zip never cuts work. While the sidecar runs (an open download, check or
  puzzle) the zip waits (`pendingZip`, shown as "update rN waits until hoster downloads are idle"
  under the JD version). The sidecar stops after 5 min without tasks (or ends otherwise); then the
  zip is unpacked on a worker thread. Tasks asked meanwhile are held and sent once it is in
  (reason while unpacking: "Updating resolver plugins"). A JD download keeps the old plugins to its end.
- Trust: the same as the core auto-update, HTTPS from emule-qt.org and the manifest's SHA-256; no
  separate signature yet (ToDo).

Publishing a refresh between releases: `scripts/publish-resolver.sh` (svn update, build, upload as
`/pub/resolver-r<rev>.zip`, rewrite only `hosterResolver` of the live manifest; refuses a revision
not newer than the live one without `--force`; `--dry-run` prints the entry). `/pub/resolver.zip` is
never overwritten: release tags carry its SHA-256. A release's manifest job writes its own zip's
entry again (`update-manifest.sh` reads `api.txt`). After a `PROTOCOL` bump, publish refreshes only
once a release with the new protocol is out: the manifest has one entry, older clients skip it.

### Release builds

- CI has no JD sources: `scripts/publish-release.sh` runs `build-hoster-resolver.sh`, rsyncs the zip to
  `https://emule-qt.org/pub/resolver.zip` and puts `Hoster-Resolver-SHA256:` in the tag message, next
  to the GeoLite2 line. `release.yml`'s geoip job checks it; only the manifest job uses it now.
  The platform bundles and Docker ship no zip (`resolver: false`, the old line kept as a comment;
  33 MB smaller): the core fetches it on the first hoster link ("Plugin updates").
  `publish-release.sh` has `BUNDLE_RESOLVER=0`: no resolver build before the tag, no
  `Hoster-Resolver-SHA256:` line (CI: a notice; the manifest job keeps `hosterResolver`). Its last
  step, after the tag push, is `publish-resolver.sh` with build (svn update, compile, upload,
  manifest entry); `--no-build` is passed on. `--skip-resolver`: no resolver step at all.
  Bundling again: `BUNDLE_RESOLVER=1` plus the commented `resolver:` lines in `release.yml`.
- ed3k in CI: the workflows check out the private `ModderMule/packmule` at the commit in
  `scripts/packmule.ref` into `libs/packmule` (still gitignored), with the `PACKMULE_TOKEN` secret
  (fine-grained PAT, Contents: read). No secret (forks, `windows-3rd.yml`): no checkout, ed3k off.
  `publish-release.sh` refuses an unpushed packmule HEAD and commits the new pin with the release.

## Logging

Hoster lines (join, resolver, Java runtime) go to `emule.hoster` (`logHoster*`, `Ed3kHosterJoin::logCategory`),
not `emule.ed3k`: the GUI's **Hoster** log tab after Torrent, shown while `hosterDownloadsOn()`, and the
`_Hoster.log` file. Tab hidden: info/errors to Log, warnings/debug to Verbose. Debug follows `verbose`.

## Tests

- `tst_Ed3kHoster`: the join on a real engine with a fake resolver (mirrors, link checks `probe_*`,
  order `rank_*`); the JD resolver's event parser; the Java probe and Adoptium parsing.
- `generic_*` (#202): plain web links not published, `private` → *Failed*. The sidecar side
  (match, DirectHTTP download, `private` for a loopback server's 302 to 10.255.255.1 with
  `loopbackHosters`) was checked by driving the real sidecar over its socket, no test rig yet.
- `tst_LinkGrabber`: the grabber with a fake resolver and backend (grouping, dupes, edits, confirm,
  crawl, deep, clipboard match, coalesced changes, save/load). `tst_HosterPanel`: the tab, pushes.
- Live, opt-in: `EMULE_HOSTER_LIVE=1` downloads a small archive.org file through the real sidecar
  and opens every container in `data/dlc`;
  `EMULE_HOSTER_LIVE_JAVA=1` fetches Temurin into a temp folder.
- `tst_HosterSpeed`: speed over real HTTP, no internet. `MockHosterServer` (own thread, `/file/x`
  302 → `/dl/x`, Range, keep-alive) behind JD's DirectHTTP, allowed for loopback URLs only by
  `JdResolverConfig::loopbackHosters` (`-Demuleqt.loopbackHosters=true`, tests only). Sidecar alone
  and the whole join (idle and with a busy main thread) must reach `EMULE_HOSTER_MIN_MIBS`
  (default 50, JD's speed on one connection); size `EMULE_HOSTER_SPEED_MIB` (512). Skips without
  a resolver.zip or Java. 2026-11-10 on an M-series Mac: sidecar ~1.2 GiB/s, join 320–680 MiB/s.
  Waits with a real `QEventLoop`: QTRY's `qWait` naps 10 ms per event batch and cut the join to
  ~35–70 MiB/s, which is the test, not the daemon.

## Status column

While an item downloads without bytes yet, the sidecar's `status` event says what the plugin does
(`Reason::HosterStep`): opening the link, talking to the hoster (with an account: logging in), solving a
captcha, connecting; `transfer` clears it. An image puzzle shows as *Puzzle* with its dialog; a browser
captcha ends as *Needs you*.

**Skipping puzzles** (as JD: a skipped link is not retried by itself, no pause). The dialog has
*Skip* and *Skip hoster*; closing it or its timeout (300 s) is *Skip*. The sidecar tells how a
puzzle ended in `needsUser{kind}`: `skipped` (no answer), `wrong` (answered, the hoster refused),
`puzzle` (no solver: a browser captcha). Reasons: `PuzzleSkipped`, `PuzzleWrong`,
`NeedsBrowserPuzzle`, `PuzzlesOff` (`puzzle` while the switch is off). All move on to the next mirror.
*Skip hoster* (`AnswerHosterPuzzle` field 2) puts the hoster's `siteOf()` in `m_skipSites` for this
run: its open puzzles are answered empty, later ones never reach the GUI, and those links end as
`HosterSkipped`. JD's own skip variants (package, all, stop downloads) are not offered.

**Solver answers**: `OpenTask.Driver` tells the solver whether its answer was right (paid ones refund wrong
ones), as JD's own `download()`. A refused answer of an automatic solver gets a new captcha, 3 per open
(`CAPTCHA_TRIES`), then `wrong`; a user's wrong answer ends the open at once. `Driver` has its own
`getLogger()`: JD sets one only in the `run()` we replace, and a captcha on a premium login (tezfiles.com:
`setHasCaptcha`) threw a NullPointerException without it. Unexpected exceptions log their top frames.

JD clears its `CaptchaBlackList` only when its download watchdog stops, which never runs in the sidecar:
a browser captcha (`BLOCK_HOSTER`, "no solver") would skip every later puzzle of that hoster. Each
`open` clears it (`OpenTask`); what to skip is the daemon's call.

JD's `CaptchaAPISolver` is switched off at sidecar start: headless, its `isEnabled()` starts MyJDownloader,
which asks for logins on the console. That once read the request pipe and hung; since protocol 2 requests
go over a loopback socket and stdin is empty, so any console read gets EOF.

## Login captchas

Some hosters ask for a captcha at login (keep2share family: k2s.cc, tezfiles.com, reCAPTCHA; the session
token is then kept as `state`, so only a new login asks). An `accountCheck` that gets one:

- sends `status{puzzle}`: `accountChecked` with `Status` → `PushHosterAccount` error `puzzle` → Options shows
  *Solving the login captcha...* (a solver service may take minutes).
- captcha solvers have 45 s alone (`LOGIN_SOLVERS_MS`); then the user is asked too, first answer wins. The
  puzzle's `puzzleEnd` (answered, timed out, solver faster) closes its window in every GUI
  (`PushHosterPuzzle` with timeout 0).
- an image captcha shows as any puzzle, with the login instead of a file. A reCAPTCHA whose page hands its
  response out (`/api/vN/reCaptcha.html?id=`, the keep2share API) comes as puzzle `kind: browser` with
  `url`: *Open Browser*, solve it there, paste the Response text. Downloads that log in get it too.
- other browser captchas still need a solver account. Unsolved = error `captcha` (the login's state stays
  unknown, never *Not valid*).
- one check per login: a second Check joins the one running (asked, or with its captcha open), another
  password cancels it. JD holds its account lock and a lock over all keep2share sites meanwhile, so a
  second check would park and ask for a captcha again. A Check lifts *Skip hoster* of its site.

## Upload sessions (`uploadSession`)

For hoster uploads (`docs/hoster-upload.local.md` §6) the sidecar logs in with JD's plugin and hands
its session to the upload worker. Hello says `uploadSession: true`.

- request `{"op":"uploadSession","id":n,"host":"…","account":{"user","password","state"?}}`; runs like
  `accountCheck` (AccountCheckerThread, login captchas, confirmation codes; no browser login)
- answer `{"id":n,"ev":"session","host":"<plugin host>","cookies":[{"name","value","domain","path"}],
  "userAgent"?:"…","props":{…},"apiKey"?:"…","state":{…}}`: cookies of the plugin browser for the
  plugin's domains, `props`/`state` = the account's plain properties, `apiKey` from XFS plugins
  (`getAPIKeyFromAccount`)
- errors `{"ev":"error","code":…}`: `noPlugin`, `login`, `captcha`, `browserLogin`, `unavailable`,
  `defect` (`io`/`private` from the generic failure path)
- C++: `Ed3kJdResolver::uploadSession(host, user, password, state)` → `uploadSessionReady(id, session)`
  or `uploadSessionFailed(id, code, message)`; puzzles and code asks still come as `taskEvent`.
  Cookie values and props are never logged

## Open (ToDo in code)

- reCAPTCHA (other than the keep2share pages above), hCaptcha, Turnstile need a browser: without a captcha solver account such links end
  as *Needs you*. A real download through a solver service is not tested yet (it costs per puzzle).
- Peers' links for plain ed3k downloads (`Ed3kDownloads`) and the links of Kad answers; only
  hoster items use them now.
- The address check of `http-source.md` §5 for the sidecar's own requests (needs a hook in JD's `Browser`).
- A signature on `resolver.zip` refreshes beyond HTTPS + the manifest's SHA-256; an OS keychain for account passwords.
