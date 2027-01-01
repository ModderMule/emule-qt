# Skins

Skin = `*.eMuleSkin.ini` profile (MFC format: `[Icons]`, `[Bitmaps]`, `[Colors]`) plus its files,
optionally a toolbar strip `*.eMuleToolbar.kad02.{png,bmp,gif}`. Parsed by `SkinEngine`,
toolbar strip by `ToolbarSkin`. Local folder: `<config>/skins/`.

## Published skins

Shipped skins live on the web server, not in the release bundles.

```
/pub/skins/<id>.zip               bundle as uploaded
/pub/skins/<id>.preview.<ext>     preview image cut out of the bundle (optional)
/pub/emuleqt-version.json         "skins" object, next to the binaries
```

`<id>` = ini file name without `.eMuleSkin.ini`, `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`.

Manifest entry (written by `scripts/publish-skin.py`, parsed by `VersionManifest`):

```json
"skins": {
  "CyberneticNeon": {
    "name": "Cybernetic Neon",
    "url": "https://emule-qt.org/pub/skins/CyberneticNeon.zip?v=160ecd95cb13ec8c",
    "sha256": "…", "size": 4949824,
    "date": "2026-11-06T13:41:40Z",
    "author": "…", "description": "…",
    "preview": { "url": "https://emule-qt.org/pub/skins/CyberneticNeon.preview.png?v=69bca896c2b79a0a",
                 "sha256": "…", "size": 322171 }
  }
}
```

`?v=` = first 16 hex of the file's sha256: the CDN caches by URL (4 h), so an overwritten
zip under a bare URL would be served stale against the new sha256. `date` = zip mtime (UTC). `author`/`description`/`preview` optional. Entries without
url + sha256 + size are ignored by the GUI.

## Bundle layout

- exactly one `*.eMuleSkin.ini`, at the zip top or inside one top folder (Finder/Explorer zips)
- preview: `preview/overview.png`, else `[Skin] Preview=<relative path>` in the ini, else none
- optional `[Skin]` keys: `Name=`, `Author=`, `Description=`, `Preview=`, `Theme=`
- `Theme=system|light|dark` (not in MFC): theme the skin is drawn for; absent or unknown = system
- toolbar speed graph `[Colors]` keys (not in MFC, each optional, unset = Options background
  choice): `SpeedGraphBk`, `SpeedGraphBorder` (frame + divider), `SpeedGraphGrid`,
  `SpeedGraphFg` (rate text), `SpeedGraphUp`, `SpeedGraphDown`; `r,g,b` or `#rrggbb`
- simple progress bar `[Colors]` keys (not in MFC, each optional): `SimpleBar` (fill, unset = green),
  `SimpleBarPaused` (unset = paler `SimpleBar`), `SimpleBarBk` (empty part), `SimpleBarText`
  (percentage, unset = picked for contrast). Used by Options → Display → "Simple progress bar"
  (Transfers, Torrents, Usenet), "Simple upload progress bar with percentage" and the hashing
  list; chunk bars keep their colours
- `[Icons]` keys: MFC `emule.rc` names (`KADEMLIA`, `STATSGENERIC`, …); icons not in MFC use
  the eMule Qt icon file's base name, each optional, unset = built-in icon:
  `Memory` (statistics Memory branch), `Ed3k`, `Usenet`, `Torrent`, `Hoster`, …
  (`SkinIcons::resourceNames`)
- `ConnectedHighNoBuddy`, `ConnectedLowNoBuddy`, `ConnectedNotNoBuddy` (not in MFC): status bar globe with a blue
  Kad arrow, Kad firewalled without a buddy; unset = the skin's `Connected…Low`
- toolbar strip anywhere in the bundle root or one folder below
- limits: zip ≤ 64 MiB, unpacked ≤ 256 MiB, ≤ 5000 entries, preview ≤ 8 MiB

```ini
[Skin]
Name=Cybernetic Neon
Author=someone
Preview=preview/overview.png
Theme=dark

[Icons]
Memory=icons/memory.ico

[Colors]
SpeedGraphBk=8,10,32
SpeedGraphUp=255,40,200
SpeedGraphDown=0,229,255
SimpleBar=200,0,0
```

## Publishing

```
scripts/publish-skin.py SKIN.zip [SKIN2.zip ...]   # upload + manifest entry
scripts/publish-skin.py SKIN.zip --dry-run          # check zip, print entry
scripts/publish-skin.py --remove <id>               # unpublish
scripts/publish-skin.py --list
```

Same `.env` keys as `publish-release.sh` (`PUBLISH_SSH_*`, `PUBLISH_REMOTE_PATH`, optional
`PUBLISH_LOCAL_JSON`, `PUBLISH_BASE_URL`). Same id again = overwrite; clients pick up the new
sha256 on their next update check. Only the `skins` key of the live manifest is rewritten.

## GUI

- toolbar context menu → **Browse Skins...** (`SkinBrowserDialog`): list from the last manifest
  of `VersionChecker`; none fetched yet → quiet fetch (no version dialog, interval untouched)
- preview: installed bundle's own preview first, else the manifest preview (sha256-checked)
- **Apply**: download (size + sha256 check), unpack to `<config>/skins/<id>/`, apply profile +
  bundle strip. A strip from another bundle is dropped; a hand-picked one stays if the bundle has none
- **Restore Default Skin**: no profile, no strip
- theme (Options → Display → Theme) on applying a profile, from any menu:
  - `Theme=light|dark` → that theme
  - Default skin → System
  - `Theme=system`/absent → System only if the current theme is the one the previous
    profile forced; a hand-picked theme stays
  - an update re-applying the active skin moves the theme only when its `Theme=` changed
  - an open Options dialog follows, so its OK does not undo it
- installed bundles carry `.skinrelease.json` (sha256, date); each manifest fetch re-installs a
  bundle whose sha256 changed (`SkinInstaller::updateInstalled`), the active one is re-applied
- automatic manifest fetches only run with version checks on (Options → General); off = only
  Browse Skins and Tools → Links → Version Check fetch it ("Check Now" of the newer-nodes
  notice, `ed3k-module.md`, is the same manual check)
- Skin Profiles / Toolbar Skins submenus also list bundles in `skins/<id>/`
