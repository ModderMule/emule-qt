#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# bundle-linux.sh — package eMule Qt for Linux (x86_64 or aarch64)
#
# Creates a tarball with binaries, config data, and translation files.
# Optionally bundles Qt libraries via linuxdeploy for a self-contained
# distribution.
#
# Usage:
#   ./scripts/bundle-linux.sh [deploy-qt] [build-dir]
#
#   deploy-qt   Bundle Qt libraries and plugins via linuxdeploy
#   build-dir   Path to the CMake build directory (default: ./build)
#
# Output:
#   eMuleQt-vX.Y.Z-linux-<arch>.tar.gz containing (arch = uname -m):
#     eMuleQt/
#       emuleqt          GUI executable
#       emulecored       daemon executable
#       emuleqt-mcp      MCP stdio bridge for AI clients
#       emuleqt-updater  auto-update installer (no Qt, no launcher)
#       lib/             Qt libraries (only with deploy-qt)
#         fallback/      libdrm, used only where the system has none
#       plugins/         Qt plugins  (only with deploy-qt)
#       config/          default config data (nodes.dat, eMule.tmpl, …)
#         webserver/     web server assets, REST playground
#       lang/            compiled translation files (.qm)
#       doc/             REST API guide and OpenAPI document
# ---------------------------------------------------------------------------

set -euo pipefail
. "$(dirname "$0")/py.sh"

DEPLOY_QT=false
BUILD_DIR=""

for arg in "$@"; do
    if [ "$arg" = "deploy-qt" ]; then
        DEPLOY_QT=true
    elif [ -z "$BUILD_DIR" ]; then
        BUILD_DIR="$arg"
    fi
done

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$(cd "${BUILD_DIR:-build}" 2>/dev/null && pwd || echo "$REPO_ROOT/build")"
VERSION=$(grep -m1 '^ *VERSION [0-9]' "$REPO_ROOT/CMakeLists.txt" | grep -oE '[0-9]+\.[0-9]+\.[0-9]+')
# Host arch: x86_64 or aarch64 (Docker arm64 image); names the tarball and linuxdeploy
ARCH="$(uname -m)"
case "$ARCH" in
    x86_64)  LD_SONAME="ld-linux-x86-64.so.2" ;;
    aarch64) LD_SONAME="ld-linux-aarch64.so.1" ;;
    *) echo "Error: unsupported arch $ARCH" >&2; exit 1 ;;
esac

GUI_BIN="$BUILD_DIR/src/gui/emuleqt"
DAEMON_BIN="$BUILD_DIR/src/daemon/emulecored"
MCP_BIN="$BUILD_DIR/src/mcpbridge/emuleqt-mcp"
UPDATER_BIN="$BUILD_DIR/src/updater/emuleqt-updater"

# -- Sanity checks -----------------------------------------------------------

if [ ! -f "$GUI_BIN" ]; then
    echo "Error: GUI binary not found at $GUI_BIN"
    echo "Build the project first:  cmake --build $BUILD_DIR"
    exit 1
fi

if [ ! -f "$DAEMON_BIN" ]; then
    echo "Error: Daemon binary not found at $DAEMON_BIN"
    echo "Build the daemon first:  cmake --build $BUILD_DIR --target emulecored"
    exit 1
fi

if [ ! -f "$MCP_BIN" ]; then
    echo "Error: MCP bridge binary not found at $MCP_BIN"
    echo "Build it first:  cmake --build $BUILD_DIR --target emuleqt-mcp"
    exit 1
fi

if [ ! -f "$UPDATER_BIN" ]; then
    echo "Error: updater binary not found at $UPDATER_BIN"
    echo "Build it first:  cmake --build $BUILD_DIR --target emuleqt-updater"
    exit 1
fi

# -- Assemble staging directory ----------------------------------------------

STAGE_DIR="$BUILD_DIR/stage/eMuleQt"

rm -rf "$BUILD_DIR/stage"
mkdir -p "$STAGE_DIR"

echo "=== Staging binaries ==="
cp "$GUI_BIN" "$STAGE_DIR/emuleqt"
cp "$DAEMON_BIN" "$STAGE_DIR/emulecored"
cp "$MCP_BIN" "$STAGE_DIR/emuleqt-mcp"
chmod +x "$STAGE_DIR/emuleqt" "$STAGE_DIR/emulecored" "$STAGE_DIR/emuleqt-mcp"
# no wrap_launcher: no Qt deps, and it runs from <configDir>/update without lib/
cp "$UPDATER_BIN" "$STAGE_DIR/emuleqt-updater"
chmod +x "$STAGE_DIR/emuleqt-updater"
echo "  emuleqt"
echo "  emulecored"
echo "  emuleqt-mcp"
echo "  emuleqt-updater"
# Hoster resolver (scripts/build-hoster-resolver.sh): next to the daemon, optional
RESOLVER_ZIP="${EMULE_RESOLVER_ZIP:-$BUILD_DIR/hoster-resolver/resolver.zip}"
if [ -f "$RESOLVER_ZIP" ]; then
    cp "$RESOLVER_ZIP" "$STAGE_DIR/resolver.zip"
    echo "  resolver.zip"
else
    echo "Warning: no resolver.zip (scripts/build-hoster-resolver.sh) — hoster downloads not bundled."
fi

# Replace a staged binary by a launcher that points it at the bundled libs.
# exec, and nothing printed: emuleqt-mcp speaks JSON-RPC on stdout.
# The two EMULEQT_ variables let the binary hand the caller's path back to what it
# starts itself (utils/BundleEnvironment.h): xdg-open, a file manager or a player
# running on our glib and OpenSSL dies in the loader on a newer distribution.
# lib/fallback joins only where the system has no libdrm: ours over a newer one breaks
# Mesa and the VA drivers. In EMULEQT_BUNDLE_LIBS, so the binary's re-exec keeps it.
wrap_launcher() {
    local name="$1"
    mv "$STAGE_DIR/$name" "$STAGE_DIR/$name.bin"
    cat > "$STAGE_DIR/$name" <<LAUNCHER
#!/bin/sh -
# "sh -" and "readlink -f --": safe for paths starting with '-'; follows a symlink in PATH (#109)
SELF="\$(readlink -f -- "\$0")"
SCRIPT_DIR="\${SELF%/*}"
EMULEQT_BUNDLE_LIBS="\$SCRIPT_DIR/lib"
for d in /usr/lib/$ARCH-linux-gnu /lib/$ARCH-linux-gnu /usr/lib64 /lib64 /usr/lib /lib /usr/local/lib ""; do
    [ -n "\$d" ] || { EMULEQT_BUNDLE_LIBS="\$EMULEQT_BUNDLE_LIBS:\$SCRIPT_DIR/lib/fallback"; break; }
    [ -e "\$d/libdrm.so.2" ] && break
done
export EMULEQT_BUNDLE_LIBS
export EMULEQT_ORIG_LD_LIBRARY_PATH="\${LD_LIBRARY_PATH-}"
export LD_LIBRARY_PATH="\$EMULEQT_BUNDLE_LIBS\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
exec "\$SCRIPT_DIR/$name.bin" "\$@"
LAUNCHER
    chmod +x "$STAGE_DIR/$name"
}

# -- Deploy Qt libraries via linuxdeploy (optional) --------------------------

if [ "$DEPLOY_QT" = true ]; then
    echo ""
    echo "=== Deploying Qt libraries via linuxdeploy ==="

    TOOLS_DIR="$BUILD_DIR/tools"
    mkdir -p "$TOOLS_DIR"

    # Pinned + SHA-256 checked: "continuous" changed what got deployed between
    # releases (networkinformation 2026-04, Wayland shells 2025-07). To bump: new
    # tag + digest (gh api repos/linuxdeploy/<repo>/releases/tags/<tag>; the Qt
    # plugin's assets carry no digest, hash the download).
    LINUXDEPLOY_TAG="1-alpha-20251107-1"
    LINUXDEPLOY_QT_TAG="1-alpha-20250213-1"
    case "$ARCH" in
        x86_64)
            LINUXDEPLOY_SHA256="c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d"
            LINUXDEPLOY_QT_SHA256="15106be885c1c48a021198e7e1e9a48ce9d02a86dd0a1848f00bdbf3c1c92724" ;;
        aarch64)
            LINUXDEPLOY_SHA256="620095110d693282b8ebeb244a95b5e911cf8f65f76c88b4b47d16ae6346fcff"
            LINUXDEPLOY_QT_SHA256="bf1c24aff6d749b5cf423afad6f15abd4440f81dec1aab95706b25f6667cdcf1" ;;
    esac
    LINUXDEPLOY="$TOOLS_DIR/linuxdeploy-$LINUXDEPLOY_TAG-$ARCH.AppImage"
    LINUXDEPLOY_QT="$TOOLS_DIR/linuxdeploy-plugin-qt-$LINUXDEPLOY_QT_TAG-$ARCH.AppImage"

    # Download unless cached; a cached copy is checked again
    fetch_tool() {
        local url="$1" sha="$2" dest="$3"
        if [ ! -f "$dest" ] || ! echo "$sha  $dest" | sha256sum -c --quiet - >/dev/null 2>&1; then
            echo "  Downloading $(basename "$dest")..."
            curl -fsSL --retry 8 --retry-delay 15 --retry-all-errors -o "$dest" "$url"
            echo "$sha  $dest" | sha256sum -c --quiet - \
                || { echo "Error: SHA-256 mismatch for $url" >&2; rm -f "$dest"; exit 1; }
        fi
        chmod +x "$dest"
    }
    fetch_tool "https://github.com/linuxdeploy/linuxdeploy/releases/download/$LINUXDEPLOY_TAG/linuxdeploy-$ARCH.AppImage" \
        "$LINUXDEPLOY_SHA256" "$LINUXDEPLOY"
    fetch_tool "https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/$LINUXDEPLOY_QT_TAG/linuxdeploy-plugin-qt-$ARCH.AppImage" \
        "$LINUXDEPLOY_QT_SHA256" "$LINUXDEPLOY_QT"

    # AppImages need FUSE; in Docker/CI extract them instead.
    # Under QEMU emulation the AppImage runtime itself may fail (exit 127),
    # so we fall back to unsquashfs which extracts the embedded squashfs
    # by finding the offset past the ELF header.
    # Flatpak better OS integration but less portable.
    extract_appimage() {
        local appimage="$1" dest="$2"
        # Try native --appimage-extract first
        if "$appimage" --appimage-extract > /dev/null 2>&1; then
            mv squashfs-root "$dest"
            return 0
        fi
        # Fallback: find squashfs magic (hsqs) offset, extract with dd, then unsquashfs.
        # Needed under QEMU emulation where the AppImage runtime can't execute.
        if command -v unsquashfs > /dev/null 2>&1; then
            local offset
            offset=$(py -c "
import sys, struct
data = open(sys.argv[1], 'rb').read()
# Find all 'hsqs' magic occurrences and pick the one that looks like
# a valid squashfs superblock (inode count > 0, block size is power of 2)
pos = 0
best = -1
while True:
    idx = data.find(b'hsqs', pos)
    if idx < 0:
        break
    # Check superblock: bytes 4-7 = inode count, bytes 12-15 = block size
    if idx + 96 <= len(data):
        inodes = struct.unpack_from('<I', data, idx + 4)[0]
        blksz = struct.unpack_from('<I', data, idx + 12)[0]
        if inodes > 0 and blksz > 0 and (blksz & (blksz - 1)) == 0:
            best = idx
            break  # first valid one is usually correct
    pos = idx + 1
print(best if best >= 0 else '')
" "$appimage")
            if [ -n "$offset" ] && [ "$offset" -ge 0 ] 2>/dev/null; then
                echo "    squashfs offset: $offset"
                local tmpimg="/tmp/squashfs_$$.img"
                tail -c +"$((offset + 1))" "$appimage" > "$tmpimg"
                unsquashfs -d "$dest" -f "$tmpimg"
                rm -f "$tmpimg"
                return 0
            fi
            echo "  Error: could not find squashfs magic in $appimage" >&2
        fi
        echo "Error: cannot extract $appimage (no unsquashfs or offset)" >&2
        return 1
    }

    if [ ! -d /dev/fuse ] && [ ! -e /dev/fuse ]; then
        echo "  FUSE not available — extracting AppImages..."
        cd "$TOOLS_DIR"
        # Tag in the dir name: a cached extraction of another version is not reused
        LD_ROOT="squashfs-root-linuxdeploy-$LINUXDEPLOY_TAG"
        QT_ROOT="squashfs-root-qt-plugin-$LINUXDEPLOY_QT_TAG"
        [ -d "$LD_ROOT" ] || extract_appimage "$LINUXDEPLOY" "$LD_ROOT"
        [ -d "$QT_ROOT" ] || extract_appimage "$LINUXDEPLOY_QT" "$QT_ROOT"
        LINUXDEPLOY="$TOOLS_DIR/$LD_ROOT/AppRun"
        # Create a wrapper so linuxdeploy can discover the Qt plugin by name on PATH
        mkdir -p "$TOOLS_DIR/bin"
        cat > "$TOOLS_DIR/bin/linuxdeploy-plugin-qt" <<WRAPPER
#!/usr/bin/env bash
exec "\$(dirname "\$0")/../$QT_ROOT/AppRun" "\$@"
WRAPPER
        chmod +x "$TOOLS_DIR/bin/linuxdeploy-plugin-qt"
        export PATH="$TOOLS_DIR/bin:$PATH"
        cd "$REPO_ROOT"
    fi

    # Set up an AppDir structure for linuxdeploy
    APPDIR="$BUILD_DIR/stage/AppDir"
    mkdir -p "$APPDIR/usr/bin"
    mkdir -p "$APPDIR/usr/share/applications"
    mkdir -p "$APPDIR/usr/share/icons/hicolor/256x256/apps"

    cp "$STAGE_DIR/emuleqt" "$APPDIR/usr/bin/emuleqt"
    chmod +x "$APPDIR/usr/bin/emuleqt"
    # The daemon too: it links Qt modules the GUI may not import (QtProtobuf)
    cp "$STAGE_DIR/emulecored" "$APPDIR/usr/bin/emulecored"
    chmod +x "$APPDIR/usr/bin/emulecored"
    [ -f "$STAGE_DIR/resolver.zip" ] && cp "$STAGE_DIR/resolver.zip" "$APPDIR/usr/bin/resolver.zip"

    # Minimal .desktop file required by linuxdeploy
    cat > "$APPDIR/usr/share/applications/emuleqt.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=eMuleQt
Exec=emuleqt
Icon=emuleqt
Categories=Network;P2P;
DESKTOP

    # linuxdeploy requires an icon. Generated by scripts/generate_app_icon.py.
    cp "$REPO_ROOT/resources/icons/app/emuleqt-256.png" \
        "$APPDIR/usr/share/icons/hicolor/256x256/apps/emuleqt.png"

    # Run linuxdeploy with Qt plugin (deploy only, no AppImage output)
    export QMAKE="${QMAKE:-$(command -v qmake 2>/dev/null || echo "")}"
    # The Qt plugin deploys every SQL driver and aborts on one whose client
    # library is missing (Mimer, Oracle, ...).  Only SQLite is used, so park
    # the others outside the plugin dir while it runs.
    SQL_DRIVERS="$("$QMAKE" -query QT_INSTALL_PLUGINS 2>/dev/null || true)/sqldrivers"
    SQL_PARKED=""
    restore_sql_drivers() {
        [ -n "$SQL_PARKED" ] || return 0
        find "$SQL_PARKED" -type f -exec mv {} "$SQL_DRIVERS/" \;
        rmdir "$SQL_PARKED"
        SQL_PARKED=""
    }
    if [ -d "$SQL_DRIVERS" ] && [ -w "$SQL_DRIVERS" ]; then
        SQL_PARKED="$(mktemp -d "$(dirname "$SQL_DRIVERS")/.sqldrivers-parked.XXXXXX")"
        trap restore_sql_drivers EXIT
        find "$SQL_DRIVERS" -maxdepth 1 -type f ! -name 'libqsqlite*' -exec mv {} "$SQL_PARKED/" \;
    fi

    # Wayland: the Qt plugin deploys libqxcb.so only, so a Wayland session ran the
    # GUI on XWayland. Qt picks wayland itself on XDG_SESSION_TYPE=wayland and falls
    # back to xcb when the plugin does not load. One libqwayland.so since Qt 6.10
    # (client moved into qtbase), libqwayland-egl/-generic before.
    QT_PLUGINS_SRC="$("$QMAKE" -query QT_INSTALL_PLUGINS 2>/dev/null || true)"
    WAYLAND_PLATFORMS=""
    for plugin in libqwayland.so libqwayland-egl.so libqwayland-generic.so; do
        [ -f "$QT_PLUGINS_SRC/platforms/$plugin" ] || continue
        WAYLAND_PLATFORMS="${WAYLAND_PLATFORMS:+$WAYLAND_PLATFORMS;}$plugin"
    done
    if [ -n "$WAYLAND_PLATFORMS" ]; then
        export EXTRA_PLATFORM_PLUGINS="$WAYLAND_PLATFORMS${EXTRA_PLATFORM_PLUGINS:+;$EXTRA_PLATFORM_PLUGINS}"
        # "waylandcompositor" is the plugin's switch for the client's shell,
        # decoration and EGL integration plugins; the compositor lib is not needed
        export EXTRA_QT_MODULES="waylandcompositor${EXTRA_QT_MODULES:+;$EXTRA_QT_MODULES}"
        echo "  Wayland platform plugins: $WAYLAND_PLATFORMS"
    else
        echo "Warning: no Wayland platform plugin in $QT_PLUGINS_SRC/platforms — X11/XWayland only."
    fi

    # Network information backends: the pinned Qt plugin predates their deployer;
    # shipped since 2026-04 via "continuous", keep them (deps deployed below)
    EXTRA_DEPS=()
    if [ -d "$QT_PLUGINS_SRC/networkinformation" ]; then
        mkdir -p "$APPDIR/usr/plugins/networkinformation"
        cp "$QT_PLUGINS_SRC/networkinformation"/*.so "$APPDIR/usr/plugins/networkinformation/"
        EXTRA_DEPS=(--deploy-deps-only "$APPDIR/usr/plugins/networkinformation")
    fi
    # deps-only runs before the Qt plugin, which sets the Qt lib path itself
    QT_LIBS_SRC="$("$QMAKE" -query QT_INSTALL_LIBS 2>/dev/null || true)"

    # Deploy Qt libs into AppDir without producing an AppImage
    LD_LIBRARY_PATH="$QT_LIBS_SRC${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        "$LINUXDEPLOY" --appdir "$APPDIR" --executable "$APPDIR/usr/bin/emulecored" "${EXTRA_DEPS[@]}" --plugin qt

    restore_sql_drivers
    trap - EXIT

    # Copy deployed libraries and plugins into our staging directory
    if [ -d "$APPDIR/usr/lib" ]; then
        cp -a "$APPDIR/usr/lib" "$STAGE_DIR/lib"
        echo "  Bundled $(find "$STAGE_DIR/lib" -name '*.so*' | wc -l | tr -d ' ') shared libraries"
    fi
    if [ -d "$APPDIR/usr/plugins" ]; then
        cp -a "$APPDIR/usr/plugins" "$STAGE_DIR/plugins"
        # Only SQLite is used (seen-files index); the other SQL drivers need client
        # libraries that are not in the tarball.
        if [ -d "$STAGE_DIR/plugins/sqldrivers" ]; then
            find "$STAGE_DIR/plugins/sqldrivers" -type f ! -name 'libqsqlite*' -delete
        fi
        # Wayland: server-buffer integrations and the non-desktop shells (IVI,
        # qt-shell, fullscreen, wl_shell) are for Qt's own compositors
        if [ -d "$STAGE_DIR/plugins/wayland-graphics-integration-client" ]; then
            find "$STAGE_DIR/plugins/wayland-graphics-integration-client" -type f \
                ! -name 'libqt-plugin-wayland-egl.so' -delete
        fi
        if [ -d "$STAGE_DIR/plugins/wayland-shell-integration" ]; then
            find "$STAGE_DIR/plugins/wayland-shell-integration" -type f ! -name 'libxdg-shell.so' -delete
        fi
        rm -f "$STAGE_DIR/lib"/libQt6WlShellIntegration.so*
        echo "  Bundled $(find "$STAGE_DIR/plugins" -name '*.so' | wc -l | tr -d ' ') Qt plugins"
    fi
    # libwayland-* stay the system's: Mesa's libEGL (never bundled) loads the same
    # libs, and an older bundled copy breaks it (mesa issue 11316). A system
    # without them has no Wayland session; the plugin fails to load, Qt uses xcb.
    rm -f "$STAGE_DIR/lib"/libwayland-*.so*
    # A platform plugin without its shell integration aborts at startup instead of
    # falling back to xcb
    if ls "$STAGE_DIR/plugins/platforms"/libqwayland*.so >/dev/null 2>&1 \
        && [ ! -f "$STAGE_DIR/plugins/wayland-shell-integration/libxdg-shell.so" ]; then
        echo "Error: Wayland platform plugin bundled without libxdg-shell.so" >&2
        exit 1
    fi
    # Qt has the plugin but the deployer skipped it (EXTRA_* renamed upstream)
    IFS=';' read -r -a wl_plugins <<< "$WAYLAND_PLATFORMS"
    for plugin in "${wl_plugins[@]}"; do
        if [ ! -f "$STAGE_DIR/plugins/platforms/$plugin" ]; then
            echo "Error: $plugin is in Qt but was not deployed" >&2
            exit 1
        fi
    done

    # Create qt.conf so emuleqt finds the bundled libs
    cat > "$STAGE_DIR/qt.conf" <<QTCONF
[Paths]
Prefix = .
Libraries = lib
Plugins = plugins
QTCONF

    # Launcher scripts that set LD_LIBRARY_PATH
    for name in emuleqt emulecored emuleqt-mcp; do
        wrap_launcher "$name"
    done

    # Clean up AppDir
    rm -rf "$APPDIR"

    echo "  Qt deployment complete"
fi

# -- Bundle OpenSSL, zlib, xz and bzip2 --------------------------------------

# Ensure lib/ directory exists (created by deploy-qt, or create it now)
mkdir -p "$STAGE_DIR/lib"

# specialdlp anti-leecher library: dlopen'ed by the daemon from lib/, not linked
DLP_LIB="$BUILD_DIR/src/daemon/libspecialdlp.so"
if [ ! -f "$DLP_LIB" ]; then
    echo "Error: specialdlp not found at $DLP_LIB" >&2
    exit 1
fi
cp "$DLP_LIB" "$STAGE_DIR/lib/libspecialdlp.so"
echo "  lib/libspecialdlp.so"

echo ""
echo "=== Bundling OpenSSL, zlib, xz and bzip2 ==="

# Use the staged binary if deploy-qt renamed it, otherwise the original
PROBE_BIN="$STAGE_DIR/emulecored.bin"
[ -f "$PROBE_BIN" ] || PROBE_BIN="$STAGE_DIR/emulecored"

BUNDLED_SYSLIBS=0
for libname in libssl.so.3 libcrypto.so.3 libz.so.1 liblzma.so.5 libbz2.so.1.0; do
    # Skip if already bundled (e.g. by linuxdeploy)
    if [ -f "$STAGE_DIR/lib/$libname" ]; then
        echo "  $libname already bundled"
        BUNDLED_SYSLIBS=$((BUNDLED_SYSLIBS + 1))
        continue
    fi

    # Find the library path via ldd
    libpath=$(ldd "$PROBE_BIN" 2>/dev/null | grep "$libname" | awk '{print $3}' || true)

    if [ -n "$libpath" ] && [ -f "$libpath" ]; then
        cp "$libpath" "$STAGE_DIR/lib/$libname"
        BUNDLED_SYSLIBS=$((BUNDLED_SYSLIBS + 1))
        echo "  $libname <- $libpath"
    else
        echo "  Warning: $libname not found via ldd"
    fi
done

echo "  $BUNDLED_SYSLIBS system libraries bundled"

# libdrm: Qt Multimedia -> libva-drm / libavutil needs it, linuxdeploy excludes it (the system's must
# win, see wrap_launcher) and a headless host has none: v0.7.46 cores did not start there.
DRM_USER=""   # probed below: the core itself may not pull libdrm in
for elf in "$PROBE_BIN" "$STAGE_DIR"/lib/*.so*; do
    # no grep -q: pipefail + SIGPIPE would lose a match
    [ -n "$(readelf -d "$elf" 2>/dev/null | grep -F 'libdrm.so.2' || true)" ] && DRM_USER="$elf"
done
if [ -n "$DRM_USER" ]; then
    drmpath=$(LD_LIBRARY_PATH="$STAGE_DIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        ldd "$DRM_USER" 2>/dev/null | awk '$1 == "libdrm.so.2" { print $3; exit }' || true)
    if [ -z "$drmpath" ] || [ ! -f "$drmpath" ]; then
        echo "Error: bundled libs need libdrm.so.2, not found on the build host" >&2
        exit 1
    fi
    mkdir -p "$STAGE_DIR/lib/fallback"
    cp -L "$drmpath" "$STAGE_DIR/lib/fallback/libdrm.so.2"
    echo "  fallback/libdrm.so.2 <- $drmpath"
fi

# If deploy-qt was not used, create launcher scripts for LD_LIBRARY_PATH
if [ "$DEPLOY_QT" = false ] && [ ! -f "$STAGE_DIR/emuleqt.bin" ]; then
    for name in emuleqt emulecored emuleqt-mcp; do
        wrap_launcher "$name"
    done
fi

# -- Copy config data --------------------------------------------------------

CONFIG_SRC="$REPO_ROOT/data/config"
CONFIG_DST="$STAGE_DIR/config"

if [ -d "$CONFIG_SRC" ]; then
    echo ""
    echo "=== Copying config data ==="
    cp -R "$CONFIG_SRC" "$CONFIG_DST"
    echo "  config/ copied ($(find "$CONFIG_DST" -type f | wc -l | tr -d ' ') files)"
    # never ship user-private files (preferences.yml, known.met, keys, ...)
    bash "$REPO_ROOT/scripts/check-private-config.sh" "$CONFIG_DST"
else
    echo "Warning: $CONFIG_SRC not found — skipping config data."
fi

# -- Copy translation files --------------------------------------------------

LANG_DST="$STAGE_DIR/lang"
mkdir -p "$LANG_DST"

LANG_BUILD_DIR="$BUILD_DIR/src/gui"
LANG_SRC_DIR="$REPO_ROOT/lang"

QM_COUNT=0
for qm in "$LANG_BUILD_DIR"/emuleqt_*.qm "$LANG_SRC_DIR"/emuleqt_*.qm; do
    [ -f "$qm" ] || continue
    base="$(basename "$qm")"
    # Skip if already copied (build dir takes precedence)
    [ -f "$LANG_DST/$base" ] && continue
    cp "$qm" "$LANG_DST/$base"
    QM_COUNT=$((QM_COUNT + 1))
done

if [ "$QM_COUNT" -gt 0 ]; then
    echo ""
    echo "=== Copying translation files ==="
    echo "  $QM_COUNT .qm files copied"
else
    echo "Warning: No .qm translation files found — skipping lang bundling."
fi
# Qt's own strings (edit menus, standard buttons) in the same languages
"$REPO_ROOT/scripts/copy-qt-translations.sh" "$LANG_DST" "$BUILD_DIR"

# -- Copy API documents -------------------------------------------------------

DOC_DST="$STAGE_DIR/doc"
mkdir -p "$DOC_DST"
cp "$REPO_ROOT/docs/openapi.json" "$REPO_ROOT/docs/rest-api.md" "$DOC_DST/"

# AppStream metadata (name, developer, license, homepage) for distro packagers
METAINFO="org.emule_qt.emuleqt.metainfo.xml"
mkdir -p "$STAGE_DIR/share/metainfo"
cp "$REPO_ROOT/resources/linux/$METAINFO" "$STAGE_DIR/share/metainfo/"

# -- Audit direct dependencies -----------------------------------------------
# Our executables may only need bundled libs or libs every desktop has. v0.5.2
# linked libOpenGL.so.0/libGLX.so.0 (GLVND) and died where libopengl0 is absent.

echo ""
echo "=== Auditing direct dependencies ==="
BASE_SONAMES=" libc.so.6 libm.so.6 libstdc++.so.6 libgcc_s.so.1 $LD_SONAME \
libpthread.so.0 libdl.so.2 librt.so.1 libGL.so.1 libEGL.so.1 "
UNBUNDLED=0
for bin in "$STAGE_DIR/emuleqt.bin" "$STAGE_DIR/emulecored.bin" "$STAGE_DIR/emuleqt-mcp.bin" \
           "$STAGE_DIR/emuleqt-updater"; do
    [ -f "$bin" ] || continue
    for soname in $(readelf -d "$bin" | awk '/\(NEEDED\)/ { gsub(/[][]/, "", $NF); print $NF }'); do
        [ -f "$STAGE_DIR/lib/$soname" ] && continue
        case "$BASE_SONAMES" in *" $soname "*) continue ;; esac
        echo "  $(basename "$bin") needs $soname: not bundled, not a base system lib" >&2
        UNBUNDLED=1
    done
done
if [ "$UNBUNDLED" -ne 0 ]; then
    echo "Error: bundle depends on libs users may not have (see above)." >&2
    exit 1
fi
echo "  All direct dependencies bundled or base system libs."

# Wayland plugins + the Qt libs only they pull in: a missing lib there fails
# silently on a user's desktop (Qt falls back to xcb or aborts the session).
# libwayland-*/libxkbcommon come from the system that runs the Wayland session.
WAYLAND_ELFS=$(find "$STAGE_DIR/plugins/platforms" "$STAGE_DIR"/plugins/wayland-* "$STAGE_DIR/lib" \
    \( -name 'libqwayland*.so' -o -path '*/wayland-*/*.so' -o -name 'libQt6Wayland*.so*' \) \
    -type f 2>/dev/null || true)
if [ -n "$WAYLAND_ELFS" ]; then
    WAYLAND_SONAMES=" libwayland-client.so.0 libwayland-cursor.so.0 libwayland-egl.so.1 libxkbcommon.so.0 "
    for elf in $WAYLAND_ELFS; do
        for soname in $(readelf -d "$elf" | awk '/\(NEEDED\)/ { gsub(/[][]/, "", $NF); print $NF }'); do
            [ -f "$STAGE_DIR/lib/$soname" ] && continue
            case "$BASE_SONAMES$WAYLAND_SONAMES" in *" $soname "*) continue ;; esac
            echo "  ${elf#"$STAGE_DIR"/} needs $soname: not bundled, not a Wayland system lib" >&2
            UNBUNDLED=1
        done
    done
    if [ "$UNBUNDLED" -ne 0 ]; then
        echo "Error: Wayland plugins depend on libs users may not have (see above)." >&2
        exit 1
    fi
    echo "  Wayland plugin dependencies bundled or system Wayland libs."
fi

# -- Audit glibc floor (only with GLIBC_MAX set, e.g. GLIBC_MAX=2.39) ---------
# The newest GLIBC_x.y any shipped ELF needs is the oldest distro it runs on.
# Bundled libs (glib, lame, ...) come from the build host, so check them too.
# v0.6.23 was built on a newer runner and needed 2.43 (issue #44).

if [ -n "${GLIBC_MAX:-}" ]; then
    echo ""
    echo "=== Auditing glibc floor (max $GLIBC_MAX) ==="
    TOO_NEW=0
    while IFS= read -r -d '' elf; do
        head -c 4 "$elf" | grep -q $'\x7fELF' || continue
        # Version needs (.gnu.version_r) only, not what a lib defines itself
        need=$(readelf -V --wide "$elf" 2>/dev/null \
            | awk '/\.gnu\.version_r/ { r = 1; next } /^Version/ { r = 0 }
                   r { for (i = 1; i <= NF; i++) if ($i ~ /^GLIBC_[0-9.]+$/) print substr($i, 7) }' \
            | sort -V | tail -1)
        [ -n "$need" ] || continue
        if [ "$(printf '%s\n%s\n' "$need" "$GLIBC_MAX" | sort -V | tail -1)" != "$GLIBC_MAX" ]; then
            echo "  ${elf#"$STAGE_DIR"/} needs GLIBC_$need" >&2
            TOO_NEW=1
        fi
    done < <(find "$STAGE_DIR" -type f \( -name '*.bin' -o -name '*.so*' -o -name emuleqt-updater \) -print0)
    if [ "$TOO_NEW" -ne 0 ]; then
        echo "Error: bundle needs a newer glibc than $GLIBC_MAX (build on an older runner)." >&2
        exit 1
    fi
    echo "  All ELF files run on glibc $GLIBC_MAX."
fi

# -- Check the package is complete --------------------------------------------
# A file that fails to reach the tarball is otherwise found by a user.

MISSING=0
for rel in emuleqt emulecored emuleqt-mcp emuleqt-updater lib/libspecialdlp.so \
           config/eMule.tmpl config/FakeFileFilter.dat config/webserver/swagger-ui-bundle.js \
           config/webserver/swagger-ui.css config/webserver/swagger-ui.LICENSE.txt \
           doc/openapi.json doc/rest-api.md; do
    if [ ! -s "$STAGE_DIR/$rel" ]; then
        echo "Error: $rel is missing from the package" >&2
        MISSING=1
    fi
done
[ "$MISSING" -eq 0 ] || exit 1

# -- Split debug info ---------------------------------------------------------
# DEBUG_SYMBOLS_DIR set (CI: KEEP_DEBUG_SYMBOLS): the DWARF of our own ELF files goes
# there as <name>.debug; the shipped file keeps only a .gnu_debuglink and its build-id,
# so the tarball stays small and a stack of "+0x" offsets still resolves (addr2line).

if [ -n "${DEBUG_SYMBOLS_DIR:-}" ]; then
    echo ""
    echo "=== Splitting debug info into $DEBUG_SYMBOLS_DIR ==="
    mkdir -p "$DEBUG_SYMBOLS_DIR"
    DEBUG_SYMBOLS_DIR="$(cd "$DEBUG_SYMBOLS_DIR" && pwd)"
    for elf in "$STAGE_DIR"/emuleqt "$STAGE_DIR"/emulecored "$STAGE_DIR"/emuleqt-mcp \
               "$STAGE_DIR"/emuleqt.bin "$STAGE_DIR"/emulecored.bin "$STAGE_DIR"/emuleqt-mcp.bin \
               "$STAGE_DIR"/emuleqt-updater "$STAGE_DIR"/lib/libspecialdlp.so; do
        [ -f "$elf" ] || continue
        readelf -h "$elf" >/dev/null 2>&1 || continue   # the wrapper scripts
        name="$(basename "$elf")"
        name="${name%.bin}"
        if ! readelf -S "$elf" | grep -q '\.debug_info'; then
            # the daemon's stacks are the point of this: no debug info there is a build error
            if [ "$name" = emulecored ]; then
                echo "Error: $elf has no debug info (build with RelWithDebInfo)" >&2
                exit 1
            fi
            echo "  $name: no debug info, skipped"
            continue
        fi
        dbg="$DEBUG_SYMBOLS_DIR/$name.debug"
        objcopy --only-keep-debug --compress-debug-sections=zlib "$elf" "$dbg"
        objcopy --strip-debug --add-gnu-debuglink="$dbg" "$elf"
        build_id="$(readelf -n "$elf" | awk '/Build ID/ { print $3 }')"
        echo "${build_id:-none}  $name" >> "$DEBUG_SYMBOLS_DIR/build-ids.txt"
        echo "  $name: build-id ${build_id:-none}, $(du -h "$dbg" | cut -f1) of debug info"
    done
fi

# -- Create tarball ----------------------------------------------------------

TAR_NAME="eMuleQt-v${VERSION}-linux-${ARCH}.tar.gz"
TAR_PATH="$BUILD_DIR/$TAR_NAME"

echo ""
echo "=== Creating $TAR_NAME ==="
tar czf "$TAR_PATH" -C "$BUILD_DIR/stage" eMuleQt

echo ""
echo "=== Done ==="
echo "Package: $TAR_PATH"
echo ""
echo "Staging contents:"
ls -lhR "$STAGE_DIR/"