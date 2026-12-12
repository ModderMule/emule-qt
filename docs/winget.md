# winget (#323)

Goal: `winget install ModderMule.eMuleQt` / `winget upgrade`, and UniGetUI lists the app.
winget = YAML manifests in `github.com/microsoft/winget-pkgs`; the binary stays on our GitHub
release. No MS account, keys or certs.

Only the Inno setup (`eMuleQt-v<ver>-win64-setup.exe`) is offered. Portable zip: no (winget
would own the folder our archive updater rewrites).

## Pieces

| what | where |
|---|---|
| first-submission manifests | `scripts/winget-manifest.sh X.Y.Z [OUTDIR]` |
| per-release PR | `winget` job in `.github/workflows/release.yml` (winget-releaser / Komac) |
| secret | `WINGET_TOKEN`: classic PAT, `public_repo`, owner has a fork of `microsoft/winget-pkgs` |

## Installer facts winget depends on (`installer/windows/emuleqt.iss`)

| iss | manifest |
|---|---|
| `AppGuid` `CB5B0652-...` | `ProductCode: '{CB5B0652-B8AA-5EA7-952F-DDB1DFF59929}_is1'`. Never change |
| `AppVersion` = plain `X.Y.Z` → ARP `DisplayVersion` | must equal `PackageVersion`, else `winget upgrade` loops |
| `AppName` / `AppPublisher` | `AppsAndFeaturesEntries` DisplayName `eMule Qt`, Publisher `eMuleQt team` |
| `PrivilegesRequired=admin` | `Scope: machine`, `ElevationRequirement: elevatesSelf` |
| `CloseApplications=force` + core stop in `PrepareToInstall` | silent upgrade with app running works |
| `[Run] ... skipifsilent` | no app launch after winget install |

`UpgradeBehavior: install` (setup over old install, keeps `[Tasks]` choice), not
`uninstallPrevious`. File types / schemes in the manifest are metadata only; the app registers
them itself (`gui::FileAssociation`).

## First submission (once, Windows)

1. Checks with the current setup:
   - `setup.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP-`: no dialog, also with GUI + core running
   - `reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{CB5B0652-B8AA-5EA7-952F-DDB1DFF59929}_is1"`:
     `DisplayVersion` = `X.Y.Z`, `Publisher` = `eMuleQt team`, `DisplayName` = `eMule Qt`
   - `unins000.exe /VERYSILENT`, then reinstall works
2. `scripts/winget-manifest.sh X.Y.Z` (Git Bash) → `build/winget/manifests/m/ModderMule/eMuleQt/X.Y.Z/`
3. `winget validate --manifest <dir>`; optional local test: `winget settings --enable LocalManifestFiles`, `winget install --manifest <dir>`
4. `winget install Microsoft.WingetCreate`, `wingetcreate submit -t <PAT> <dir>`
5. New package review: few days. Live ~1 day after merge: `winget search ModderMule.eMuleQt`

## Each release

`winget` job opens the version PR from the token owner's fork; updates of an existing package
usually auto-merge within hours. Not in any `needs`; no token → warning only. Re-run of an
already submitted version → harmless red job.

Manual fallback: `wingetcreate update ModderMule.eMuleQt -v X.Y.Z -u <setup url> --submit -t <PAT>`

## Coexistence with our updater

Both stay. Same setup + AppId, so whichever updates first moves ARP `DisplayVersion` and the
other sees "up to date". Core `--autoupdate` runs the same setup `/VERYSILENT` when
`unins000.exe` exists (`AutoUpdater::packageKey`). winget lags our manifest by hours (PR +
index rebuild). No "installed via winget" switch: winget can't tell the app.

## Later

- GUI new-version box could mention `winget upgrade ModderMule.eMuleQt`
- arm64 installer entry once a Windows arm64 setup ships again
- MS Store listing is separate (Partner Center), not needed for winget/UniGetUI

## Checklist

- [x] manifest script, release job
- [x] local manifest install/uninstall test, 0.8.14 (`winget list` only matches once in the source)
- [x] uninstall no longer drops `.nzb`/`.torrent`/`.dlc` of other (portable) installs: `dropFileType` checks the exe path
- [ ] first submission merged
- [ ] fork of `microsoft/winget-pkgs` + `WINGET_TOKEN` secret
- [ ] next release: job PR auto-merged, `winget upgrade` picks it up
- [ ] reply on #323
