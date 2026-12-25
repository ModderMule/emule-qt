# Qt upgrade

Current: **6.12.1**. Minimum: **6.10** (`endFilterChange(Direction)`; `QHash::tryInsert`, `QHttpServerConfiguration` need 6.9). Places that name the Qt version, and what to check after a bump.
Line numbers drift: search for the old version (last section).

## 1. Mac development install

1. `scripts/upgrade-qt.local.py --to <ver>` (local script, not in git; `--dry-run` first). Installs
   the same components in `~/Qt`, removes the old version, lists files still naming the old path.
2. `libs/qDonkey` (own repo) needs the Android and iOS kits too; check that they came along.
3. Stale CMake caches: delete `CMakeCache.txt` in `build*/`, or use new build dirs.
   CLion / Qt Creator: set the kit to the new path.

## 2. Files to change

### Build

| File | What |
|---|---|
| `CMakeLists.txt` | hint paths: Windows list (add the new one in front), macOS, Linux |
| `CMakeLists.txt` | `find_package(Qt6 6.10 ...)`: the minimum; raise it when the code uses a newer API without a `QT_VERSION` guard. Same number in `eMuleQt.pro`, `tests/tst_Smoke.cpp`, `README.md`, `docs/windows-build.md` |
| `QtVersion.props` | `QtInstall`, e.g. `6.12.1_msvc2022_64`. Each Windows machine must register a kit of that name in Qt VS Tools (Extensions > Qt VS Tools > Qt Versions), else MSBuild finds no Qt |
| `scripts/bundle-macos.sh` | `macdeployqt` candidate path |
| `scripts/localize.sh` | known `lupdate` / `lrelease` path |
| `scripts/qdonkey-run.sh` | `QT_VER` default |

Examples only: `scripts/build-win.ps1`, `bundle-win.ps1`, `generate-vs.ps1` (`-QtDir C:\Qt\...`).

### CI

| File | What |
|---|---|
| `.github/workflows/linux.yml` | `QT_VERSION` and `QT_ROOT_DIR`; the cache key follows `QT_VERSION` |
| `.github/workflows/macos.yml`, `macos-intel.yml` | `version:` of install-qt-action |
| `.github/workflows/windows.yml` | 6 lines: commented action, module list (2 ×), `$aqtArgs`, `New-Item`, `$root` |
| `.github/workflows/windows-3rd.yml` | `$qtVersion`, artifact name `...-qt683`. Windows 7 build of Qt from `xanasoft/qt-builds`: only versions they publish |
| `.github/workflows/docker.yml` | nothing; builds `docker/emuleqt/Dockerfile` |

### Docker

| File | What |
|---|---|
| `docker/emuleqt/Dockerfile` | `ARG QT_VERSION`: the **official image**. Easy to miss: no CI file names its version. New system libs go to the builder's apt list (`libva-dev` since 6.12); the runtime stage fails on a lib that is missing |
| `docker/daemon.Dockerfile` | comment, aqt, 3 × `ENV`, 2 × `COPY --from=builder /opt/Qt/<ver>` |
| `docker/Dockerfile` | comment, aqt, 3 × `ENV` |
| `docker/linux-builder/Dockerfile` | `ARG QT_VERSION`; then rebuild `emuleqt-linux-builder:latest` (section 3) |
| `docker/linux-builder/x64.Dockerfile` | `ARG QT_VERSION`; then rebuild `emuleqt-linux-builder:x64` (section 3). Packages follow `linux.yml` |

### Docs

| File | What |
|---|---|
| `README.md` | "Qt 6.10+" (minimum) under Requirements |
| `docs/windows-build.md` | "Qt 6.10 (or later)" (minimum) 2 ×, kit name 1 × as `QtVersion.props` |
| `dev/minidump/README.md` | Qt PDB path: `qt6_6103`, `qt.qt6.6103...` = version without dots |
| `docs/qt-upgrade.md` | "Current", the behind list in section 5 |
| `libs/qDonkey/docs/mobile-builds.md`, `architecture.md` | paths, kit names, NDK (own repo) |
| `libs/qDonkey/CMakeLists.txt` | minimum in `find_package` (own repo) |

Leave alone: `docs/porting-plan*.md` (history).

### macOS floor

A Qt minor bump can raise the oldest macOS (6.12: 14.4). Then also:

- `MACOSX_DEPLOYMENT_TARGET` in `macos.yml` and `macos-intel.yml` (and the comment above it)
- `macOS 14.4+` in the table of `release.yml`
- comment and example in `scripts/build-macos-deps.sh`

## 3. Local Linux builder image

Arch follows the host (arm64 on Apple silicon). Build context is `scripts/`
(only `build-linux-deps.sh` is copied).

```bash
docker tag emuleqt-linux-builder:latest emuleqt-linux-builder:qt<old>     # way back
docker build -f docker/linux-builder/Dockerfile -t emuleqt-linux-builder:latest scripts
docker run --rm emuleqt-linux-builder:latest qmake -query QT_VERSION
```

Use (Qt is always at `/opt/qt`):

```bash
touch /tmp/empty.env    # hides the Mac paths and keys in .env
docker run --rm -v "$PWD":/src:ro -v /tmp/empty.env:/src/.env:ro -v emuleqt-linux-build:/b \
  emuleqt-linux-builder:latest sh -c '
    cmake -S /src -B /b -G Ninja -DCMAKE_BUILD_TYPE=Release -DEMULE_RELEASE_DEBUG_INFO=OFF \
      -DEMULE_BITTORRENT=ON -DOPENSSL_ROOT_DIR=/opt/linux-deps -DOPENSSL_USE_STATIC_LIBS=OFF \
      -DCMAKE_PREFIX_PATH="/opt/qt;/opt/linux-deps" && cmake --build /b'
```

- After a Qt change remove `CMakeCache.txt` and `CMakeFiles/` in the `emuleqt-linux-build` and `emuleqt-linux-build-x64` volumes
  (or use a new volume): the cache keeps the old Qt paths.
- Tests: `-e LC_ALL=en_US.UTF-8` (the `C` locale sorts no numbers: `tst_BtTorrentCreator`), `--tmpfs /tmp:size=3g`.
  Keep ~15 GB free in Docker: a full disk looks like random test failures.

`emuleqt-linux-builder:x64` is the second local image: Ubuntu 22.04 + gcc 12 like `linux.yml`, emulated on
Apple silicon, volume `emuleqt-linux-build-x64`. Qt is at `/opt/qt` here too (before: `/opt/Qt/<ver>/gcc_64`).

```bash
docker build --platform linux/amd64 -f docker/linux-builder/x64.Dockerfile \
  -t emuleqt-linux-builder:x64 scripts
docker run --rm --platform linux/amd64 emuleqt-linux-builder:x64 qmake -query QT_VERSION
```

## 4. Before and after

- All kits and modules published? `aqt list-qt linux desktop --modules <ver> linux_gcc_64`, same for
  `linux_arm64` / `linux_gcc_arm64`, `mac`, `windows`. Modules: `qthttpserver qtwebsockets qtmultimedia
  qtgrpc`.
- Windows: aqt misses newer repo layouts, see `scripts/aqt-win.py`; `windows.yml` uses the mirror `ftp.fau.de`.
- New system libraries: on Linux `ldd /opt/qt/lib/*.so | grep "not found"`. 6.12's Multimedia needs
  libva (`libva-dev` to link, `libva2 libva-drm2 libva-x11-2` at run time), otherwise linking fails with
  ``undefined reference to `vaErrorStr'``. Add a new library to all of: `linux.yml`, `docker/emuleqt/Dockerfile`,
  both files in `docker/linux-builder/`, `docker/daemon.Dockerfile`, `docker/Dockerfile` where they need it.
- Bundled libs can change what they link: `scripts/bundle-linux.sh` stops with `bundled libs need libdrm.so.2`
  when a lib needs it and it is not found. Build `docker/emuleqt/Dockerfile` once before the release:
  a bundling error there costs the whole Docker job.
- gcc + 6.12: `list.append({a, b, {}})` with two `QString`s is ambiguous: name the type (`append(Item{...})`).
- Private layouts that follow Qt: `UiState::repairedHeaderState` (QHeaderView state, checked on 6.10);
  Wayland plugin names in `scripts/bundle-linux.sh`.
- Version-dependent tests: `kRelayMinQt` (6.12.1) in `tests/tst_BindInterface.cpp`: Qt before it can
  lose the end of a large HTTP body behind `PinnedRelay`. The two tests are skipped on older Qt;
  drop the skip when the minimum reaches 6.12.1.
- Run `ctest -LE live` on macOS and in the builder image.
- Start each bundle once: TLS, SQLite, the platform plugins, Multimedia.

## 5. Known to be behind (2026-11-30)

| Where | Qt |
|---|---|
| `.github/workflows/windows-3rd.yml` (Windows 7) | 6.8.3: below the minimum, does not configure. The newest `xanasoft/qt-builds` is 6.8.4 |
| `dev/minidump/README.md` | 6.10.3 |
| `libs/qDonkey/docs/architecture.md` | 6.10.2 |

Missed in the 6.12.1 round and raised later: `docker/emuleqt/Dockerfile` (shipped 6.10.3), `QtVersion.props`
(6.10.2), `emuleqt-linux-builder:x64` (6.10.3). Run the search below with every older version too.

## Find the rest

```bash
OLD=6.12.1
git grep -nF -e "$OLD" -e "${OLD//./}" -- . ':(exclude)srchybrid' ':(exclude)*.ts'
grep -rnF "$OLD" libs/qDonkey --include='*.md' --include='*.txt' --include='*.sh' --exclude-dir='build*'
git grep -nE '6\.(8|10|11)\.[0-9]' -- .github docker scripts CMakeLists.txt QtVersion.props   # laggards
```
