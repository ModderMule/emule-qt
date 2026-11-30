# PowerShare

Requesters of chosen shared files are served ahead of the normal upload queue. Idea from MorphXT
(ZZ upload system). Options: *Advanced options › Uploads*; per file: *Shared Files › right-click ›
PowerShare* (advanced mode). **Off** by default: no file has it until the user switches it on.
eD2K only, complete files only.

Code: `transfer/PowerShare.{h,cpp}` (automatic mode), `transfer/PowerShareMode.h` (modes, rule),
`files/SourceAvailability.{h,cpp}` (estimate), `files/AvailabilityLookup.{h,cpp}` (server + Kad),
`search/ServerHashSearch` (shared with `PartFileSizeLookup`), `UpDownClient::queueScore()` /
`inPowerShareLane()`, `UploadQueue::powerShareCapped()`. Tests: `tst_PowerShare`, `tst_UploadQueue`.

## Lane

- Order: friend slot, PowerShare, rest. Inside a lane the normal score decides. The shown score is
  the plain one, the queue position counts the lane.
- Banned, bad identity, GPL evildoer, anti-leecher verdict: no lane.
- Passes the soft queue limit, not the hard one.
- `powerShareSlotPercent` (75): at most that share of the slots while someone else could take the
  next one; at least one slot, and one always left for the rest. No KB/s caps as in MorphXT: the
  bandwidth coordinator splits the line.
- Score kick (full chunks off) compares within a lane. Else PowerShare waiters would end every normal upload.
- IPv4/IPv6 slot alternation only within a lane.

## Modes

Off / On / Automatic, global (`powerShareMode`) or per file. On has no limits. Automatic:

- on at ≤ `powerShareOnSources` (2) complete sources, us included; off at ≥ `powerShareOffSources` (5)
- off after `powerShareStopCopies` (3) copies uploaded all-time, 0 = never
- count unknown: only the copies limit counts; with that off → no PowerShare
- a state is held 30 min, except for the copies limit and the first count after a guess (judged as
  if the file were off)
- nothing is switched on while a lookup is due or under way (a connected network only): the server
  answers after 0.3 s, Kad after 20–40 s, and they are often far apart
- only files with a requester, every 10 s

## Complete sources

`max(local, server, kad')`, never summed (same peers everywhere). Unknown ≠ 0.

| signal | from | |
|---|---|---|
| local | our requesters' reported counts (`updatePartsInfo`) | only if at least one reported |
| server | `ed2k::<hash>` search, `FT_COMPLETE_SOURCES` | tells complete from partial; one server, offered files only; 0 complete where we published = no answer |
| kad' | distinct publishers of the hash | partial ones included, hence reduced |

Plain max over Kad's raw count would be wrong: a hot release has many partial holders, taken as
complete they end PowerShare just when it is needed. So `kad' = min(kad − partial requesters,
kad × server complete share)`, the share only from 3 server sources on, at least 1.

Lookups: by hash only, a network only while connected, each at most once per 12 h per file (kept in
known.met, `FT_SOURCEAVAILABILITY`), one file per minute, the one most wait for first, only
automatic files someone waits for. Answers older than 36 h count as unknown.

Seen live (2026-11-30, 10 servers): hash search answered as the keyword rows said, except on one
server without `ed2k::` search (unknown); the complete tag was on every row of the 4
servers looked at closer; the same file had 174/0 on one server and 23/23 on another.

Discarded: Kad keyword search (publishers' own guesses), asking each source as a downloader
(exact, but a connection per source and may look like a fake download). See `SourceAvailability.h`.
