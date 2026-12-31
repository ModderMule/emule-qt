# Shared file upgrade

One version number per shared file, so a new build can bring files shared by an older one up to date
once. Code: `src/core/files/SharedFileUpgrade.{h,cpp}`.

- **Stamp**: `FT_UPGRADEVER` (0x91) in the file's `known.met` record; no tag = 0. Values 1–3 were the
  media extractor's own version before; the count goes on from there.
- **Current version**: `kSharedFileVersion`. New files get it when hashed.
- **Steps** (`kSteps`): version, work, which files it concerns. A file gets the work of all steps it
  missed in one read. A file no missed step concerns is stamped without a read.

| Version | Work | Files |
|---|---|---|
| 1–3 | media info | all |
| 4 | media info: audio languages (#360) | media extension, or media tags found before |

## When and how fast

- 5 min after the start plus 0–10 min at random.
- At half of `transfer.hashingDiskLoad` (80 → 40 %, 100 → 50 %), one read at a time per drive, low
  priority. It shares the drive's budget with hashing.
- Cost: only the header is read, 12 B to 4 KiB for a file that is no media, never more than 2 MiB.
  Nothing is hashed.
- A stop loses nothing: files read are stamped, the rest follows at the next start. Unreadable
  files keep their stamp and are tried again at the next start.
- ed3k: new media tags go out with each keyword record's next refresh (within 24 h), no extra
  stores (`Ed3kShared::refreshPriorities`, packmule `swap_media`).

Off: `files.upgradeSharedFiles: false` in `preferences.yml` (default `true`, YAML only, read at core
start). Old files then keep what they have; files hashed from now on are not affected. Nothing is
read either with `transfer.extractMetaData: 0`.

## Adding a step

1. Raise `kSharedFileVersion`, add a line to `kSteps`. Never change or reuse an old line.
2. Media info: done, `KnownFile::readMetaData` / `applyMetaData` do the rest.
3. Other work: a new `Work` flag, its read in `startBatch()` (worker thread), its result applied next
   to `applyMetaData` (main thread). `applyMetaData` sets the stamp, also after "Rebuild meta data":
   other work must be done before it.
