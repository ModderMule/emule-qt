#!/usr/bin/env bash
# Copies Qt's own qtbase_<lang>.qm (edit menus, dialogs, standard buttons) next to the
# emuleqt_*.qm already in <lang_dst>, one per app language. Used by bundle-linux.sh and
# bundle-macos.sh; bundle-win.ps1 does the same.
#
# Usage: copy-qt-translations.sh <lang_dst> <build_dir>
# Qt's translations dir: $QT_TRANSLATIONS_DIR, else Qt6_DIR of <build_dir>/CMakeCache.txt,
# else qmake -query QT_INSTALL_TRANSLATIONS.
set -euo pipefail

LANG_DST="$1"
BUILD_DIR="$2"

QT_TR="${QT_TRANSLATIONS_DIR:-}"
if [ -z "$QT_TR" ] && [ -f "$BUILD_DIR/CMakeCache.txt" ]; then
    qt6dir="$(sed -n 's/^Qt6_DIR:PATH=//p' "$BUILD_DIR/CMakeCache.txt" | head -1)"
    [ -n "$qt6dir" ] && [ -d "$qt6dir/../../../translations" ] && QT_TR="$qt6dir/../../../translations"
fi
if [ -z "$QT_TR" ]; then
    QMAKE_BIN="${QMAKE:-$(command -v qmake6 2>/dev/null || command -v qmake 2>/dev/null || true)}"
    [ -n "$QMAKE_BIN" ] && QT_TR="$("$QMAKE_BIN" -query QT_INSTALL_TRANSLATIONS 2>/dev/null || true)"
fi
if [ -z "$QT_TR" ] || [ ! -d "$QT_TR" ]; then
    echo "Warning: Qt translations dir not found — Qt's own strings stay English."
    exit 0
fi

count=0
for qm in "$LANG_DST"/emuleqt_*.qm; do
    [ -f "$qm" ] || continue
    code="$(basename "$qm" .qm)"
    code="${code#emuleqt_}"        # zh_CN
    for c in "$code" "${code%%_*}"; do
        if [ -f "$QT_TR/qtbase_$c.qm" ]; then
            cp "$QT_TR/qtbase_$c.qm" "$LANG_DST/"
            count=$((count + 1))
            break
        fi
    done
done
echo "  $count Qt translation file(s) copied from $QT_TR"
