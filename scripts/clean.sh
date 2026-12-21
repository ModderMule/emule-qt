#!/bin/sh
# Deletes eMuleQt build output: packmule, lockerup (Rust) + qDonkey via their own clean.sh,
# then the eMuleQt build*/ dirs and scripts/ed3k-hashbody/target, then every local eMuleQt
# Docker image via clean-docker.sh (latest too). Sources and configs stay.
#
#   scripts/clean.sh [-n]
#     -n   dry run: only list what would go
set -eu

dry=0
usage() { sed -n '2,7s/^# \{0,1\}//p' "$0"; }
while getopts nh opt; do
    case "$opt" in
        n) dry=1 ;;
        h) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done
shift $((OPTIND - 1))

repo="$(cd "$(dirname "$0")/.." && pwd -P)"
failed=0

for sub in packmule lockerup qDonkey; do
    script="$repo/libs/$sub/scripts/clean.sh"
    if [ ! -f "$script" ]; then
        echo "missing  $script" >&2
        failed=$((failed + 1))
        continue
    fi
    echo "== $sub"
    if [ "$dry" = 1 ]; then
        sh "$script" -n || failed=$((failed + 1))
    else
        sh "$script" || failed=$((failed + 1))
    fi
done

echo "== eMuleQt"
for b in "$repo"/build* "$repo"/scripts/ed3k-hashbody/target; do
    [ -d "$b" ] && [ ! -L "$b" ] || continue
    kb="$(du -sk "$b" 2>/dev/null | cut -f1 || true)"
    if [ "$dry" = 1 ]; then
        echo "would rm $((${kb:-0} / 1024)) MB  $b"
    else
        echo "rm       $((${kb:-0} / 1024)) MB  $b"
        rm -rf "$b" || { echo "FAILED   $b" >&2; failed=$((failed + 1)); }
    fi
done

echo "== Docker images"
if [ "$dry" = 1 ]; then
    bash "$repo/scripts/clean-docker.sh" -n || failed=$((failed + 1))
else
    bash "$repo/scripts/clean-docker.sh" || failed=$((failed + 1))
fi

[ "$failed" = 0 ]
