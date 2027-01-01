# Portable mode

A portable copy keeps config + Incoming/Temp in its own folder and runs its own core,
like a `--config` profile. Several copies run side by side, each GUI starting the
`emulecored` next to it.

## Enabling

| OS | Portable when | Data root | Config |
|---|---|---|---|
| Windows | default (`multiUserSharing: 2`, release zip) | `<exe dir>` | `<exe dir>/config` |
| macOS | `eMuleQt/` dir next to `eMule Qt.app` | `<app dir>/eMuleQt` | `.../eMuleQt/Config` |
| Linux | `eMuleQt/` dir next to the `.AppImage`, or next to `emuleqt` (tarball) | `<app dir>/eMuleQt` | `.../eMuleQt/Config` |

Without that dir macOS/Linux use the home default `~/eMuleQt`. To move an existing setup,
move `~/eMuleQt` into the app folder. A dir equal to `~/eMuleQt` never counts as portable.

## Behaviour

- `AppConfig::isPortableProfile()`: portable and no `--config`.
- No per-user core lock (`emulecored-user.lock`): a portable core never blocks or attaches
  to another install's core. Setup (per-user config) installs keep one core per user.
- Single GUI instance keyed by exe dir + config dir, not per user.
- Configured core mode (`ipcDaemonPath`: path or `local`) and remote IPC address are kept.
- Ports: a taken IPC port moves to a free one; TCP/UDP/BitTorrent move only on first start
  (wizard not done). Configured ports are kept: a copied, configured folder needs its
  ports changed by hand before both run.
- Paths inside the folder (config, Incoming, Temp, shared dirs, category incoming) are
  stored relative in `preferences.yml`, so the folder can move or change drive. An older
  file's absolute paths under the old folder are rebased on load (#317). Paths outside
  stay absolute. Setup installs (`multiUserSharing: 0/1`) and `--config` keep absolute paths.
- Updates overlay program files only; the portable data dir is never touched.
- File types / ed2k links: the last started copy registers itself.

## File associations (#373)

First start wizard (Tools > eMule First Runtime Wizard): "Open with eMule Qt" boxes pick the types,
"Portable mode" (default off) picks how long they stay registered. Change it later in
Options > General, under "Handle eD2K Links"; it counts from the next exit. Independent of the
portable folder layout above. Not on macOS (the system keeps the default app).

| Portable mode | Start | Exit |
|---|---|---|
| off | registered once, when the choice changes | stays registered |
| on | chosen types registered | removed; per-user values of other programs put back (Windows) |

- On: another program's Explorer "default app" pick is not overridden at start.
- After a crash or power loss the entries stay until the next normal exit.
- Wizard closed without Finish on a fresh install: every type is claimed, portable mode off.
- Linux: one shared `emuleqt.desktop`; another copy's entry is replaced, not put back.
  The "Menu entry" box is separate and stays.
- Remove by hand: `emuleqt.exe --unregister-file-types`. Do it before deleting a portable
  folder with portable mode off. The setup's uninstaller runs it itself.

Windows registry, all under `HKEY_CURRENT_USER`, never `HKLM`:

| Key | When |
|---|---|
| `Software\Classes\ed2k`, `ed3k`, `.emulecollection`, `.ed3kset`, `eMuleQt.emulecollection`, `eMuleQt.ed3kset` | eD2K/ed3k links |
| `Software\Classes\magnet`, `.torrent`, `eMuleQt.torrent` | Torrents |
| `Software\Classes\.nzb`, `eMuleQt.nzb` | NZB files |
| `Software\Classes\.dlc`, `eMuleQt.dlc` | Options > ed3k > Hoster |
| `Software\Microsoft\Windows\CurrentVersion\Run`, value `eMuleQt` | Start with Windows (stays in portable mode) |
| `Software\Microsoft\Windows\...\UserChoice`, `UserChoiceLatest` of a claimed type | another program's pick is deleted when the type is claimed with portable mode off, or ticked again in Options |
