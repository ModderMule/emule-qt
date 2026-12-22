# PowerShare

Requesters of chosen shared files are served ahead of the normal upload queue. Idea from MorphXT
(ZZ upload system). Options: *Advanced options › Uploads*; per file: *Shared Files › right-click ›
PowerShare* (advanced mode). **Off** by default: no file has it until the user switches it on.
eD2K and ed3k, complete files only.

Code: `transfer/PowerShare.{h,cpp}` (automatic mode), `transfer/PowerShareMode.h` (modes, rule),
`files/SourceAvailability.{h,cpp}` (estimate), `files/AvailabilityLookup.{h,cpp}` (server + Kad + ed3k),
`src/ed3k/Ed3kPowerShare.{h,cpp}` (ed3k's side), packmule `file/auto_queue.rs` (ed3k's lane),
`search/ServerHashSearch` (shared with `PartFileSizeLookup`), `UpDownClient::queueScore()` /
`inPowerShareLane()`, `UploadQueue::powerShareCapped()`. Tests: `tst_PowerShare`, `tst_UploadQueue`,
`tst_Ed3kPowerShare`, packmule `auto_queue` tests.

## Lane

- Order: friend slot, PowerShare, rest. Inside a lane the normal score decides. The shown score is
  the plain one, the queue position counts the lane.
- Banned, bad identity, GPL evildoer, anti-leecher verdict: no lane.
- Passes the soft queue limit, not the hard one.
- `powerShareSlotPercent` (75): at most that share of the slots while someone else could take the
  next one; at least one slot, and one always left for the rest. No KB/s caps as in MorphXT: the
  bandwidth coordinator splits the line.
- Preemption (as MorphXT), `preemptForPowerShare()`: no room for one more slot, a reachable PowerShare
  client waits and the lane is under its share: the newest normal upload keeps its slot 10 s more, then
  the waiter gets it. Never friend, collection or PowerShare slots; one at a time. Called off if a slot
  opens or the waiter leaves. If the waiter can't be dialled nobody loses a slot.
- Who lost the slot goes to the top of the queue: above PowerShare, below the friend slot, wait time
  kept. Its next slot is not taken again, else the same client would go round. Not kept over a restart.
- Score kick (full chunks off) compares within a lane. Else PowerShare waiters would end every normal upload.
- IPv4/IPv6 slot alternation only within a lane.

## ed3k

One mode and one automatic state per file, both networks: a release many have on eD2K is not rare
on ed3k. `Ed3kShared` tells the engine (`ed3k_power_share`, within a minute of a change), ed3k-only
files too. Files another join serves (torrent, hoster, Usenet) have no lane on ed3k.

- Order in packmule: turn ended for a bid, failed slot offer (both owed by the spec), friend slot,
  PowerShare, rest. Bids still end any normal turn.
- Whoever pays with credits comes before PowerShare: a free slot goes to the credit lane first, a
  PowerShare request doesn't take it at once while an eligible bid waits. The bidder's rank in the
  normal queue doesn't change (credit.md §5.1: a bid doesn't move the entry).
- No preemption on ed3k: a running turn ends only as the spec says.
- Same slot share (`ed3k_power_share_slots`, set from `powerShareSlotPercent`), per key; a paid turn
  and a LAN peer don't count.
- A due turn (16 MiB / 1 h) ends as any other; then one other waiter gets a slot first, as with the
  friend slot. Local policy (Protocol.md §12.5), nothing on the wire.

## Modes

Off / On / Automatic, global (`powerShareMode`) or per file. On has no limits. Automatic:

- on at ≤ `powerShareOnSources` (2) complete sources, us included; off at ≥ `powerShareOffSources` (5)
- off after `powerShareStopCopies` (3) copies uploaded all-time, 0 = never
- count unknown: only the copies limit counts; with that off → no PowerShare
- a state is held 30 min, except for the copies limit and the first count after a guess (judged as
  if the file were off)
- nothing is switched on while a lookup is due or under way (a connected network only): the server
  answers after 0.3 s, Kad after 20–40 s, and they are often far apart
- only files with a requester (eD2K or ed3k), every 10 s
- kept across restarts per file (on/off, guessed, time of the switch; `FT_POWERSHAREAUTO`) while
  `rememberUploadQueue` is on. In known.met / known_ed3k.met, not uploadqueue.met: that one waits for
  eD2K or Kad and ends after 1 h. Time off counts for the 30 min; the next requester has it judged as usual
- `powerShareKeywords` (comma separated, any case, part of the file name): not empty = automatic, by
  the options or by hand, only for files with one of them, no lookup for others. A file that loses
  its keyword goes off at once. On and Off by hand, and On for all files, need none.
- copies: eD2K's all-time bytes + `FT_ED3KUPLOADED` (ed3k's finished turns, counted since 2026-11-30)

## Complete sources

`max(local, server, kad', ed3k')`, never summed (same peers everywhere). Unknown ≠ 0.

| signal | from | |
|---|---|---|
| local | our requesters' reported counts (`updatePartsInfo`) | only if at least one reported |
| server | `ed2k::<hash>` search, `FT_COMPLETE_SOURCES` | tells complete from partial; one server, offered files only; 0 complete where we published = no answer |
| kad' | distinct publishers of the hash | partial ones included, hence reduced |
| ed3k' | distinct node IDs of a source search by root, anonymous ones too, us not counted twice | as Kad's; its own partial requesters |

Plain max over Kad's raw count would be wrong: a hot release has many partial holders, taken as
complete they end PowerShare just when it is needed. So `kad' = min(kad − partial requesters,
kad × server complete share)`, the share only from 3 server sources on, at least 1. `ed3k'` the same way.

Lookups: by hash only, a network only while connected, each at most once per 12 h per file (kept in
known.met, `FT_SOURCEAVAILABILITY`), one file per minute, the one most wait for first, only
automatic files someone waits for. Answers older than 36 h count as unknown.

Shown in Uploading, On Queue and Shared Files (extended controls): the estimate, and by the header menu the four
figures it comes from; Kad's and ed3k's raw, their partial requesters in the tooltip. Answers past
36 h are left out, as in the estimate. One walk per file and reply (`powerShareSourceCounts`), ed3k
rows by root (`PowerShare::ed3kFile`).

Seen live (2026-11-30, 10 servers): hash search answered as the keyword rows said, except on one
server without `ed2k::` search (unknown); the complete tag was on every row of the 4
servers looked at closer; the same file had 174/0 on one server and 23/23 on another.

Discarded: Kad and ed3k keyword search (publishers' own guesses), asking each source as a downloader
(exact, but a connection per source and may look like a fake download). See `SourceAvailability.h`.
