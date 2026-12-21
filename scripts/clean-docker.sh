#!/usr/bin/env bash
# Removes local eMuleQt Docker images: ghcr.io/<owner>/emuleqt, docker.io/<user>/emuleqt and
# local emuleqt:<version|latest|edge> builds. Rig tags (emuleqt:natnet, ...) and other repos stay.
#
#   scripts/clean-docker.sh [-n] [-k VERSION]
#     -n           dry run: only list what would go
#     -k VERSION   keep VERSION (e.g. 0.8.25), its X.Y tag and latest/edge when they are the
#                  same image; every other version goes (publish-release.sh)
set -euo pipefail

dry=0
keep=""
usage() { sed -n '2,8s/^# \{0,1\}//p' "$0"; }
while getopts nk:h opt; do
    case "$opt" in
        n) dry=1 ;;
        k) keep="${OPTARG#v}" ;;
        h) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done

if ! command -v docker >/dev/null; then
    echo "no docker CLI: nothing to clean"
    exit 0
fi
if ! docker info >/dev/null 2>&1; then
    ctx="$(docker context show 2>/dev/null || echo '?')"
    echo "docker daemon not reachable (context '$ctx'); start it or pick another: docker context use <name>" >&2
    exit 1
fi

# repo:tag id, eMuleQt images only
refs="$(docker image ls --format '{{.Repository}}:{{.Tag}} {{.ID}}' | awk '{
    n = split($1, a, ":"); tag = a[n]; repo = substr($1, 1, length($1) - length(tag) - 1)
    if (repo ~ /\/emuleqt$/) print
    else if (repo == "emuleqt" && tag ~ /^([0-9]+\.[0-9]+(\.[0-9]+)?|latest|edge)$/) print
}')"

# ids of the kept version: its other tags (X.Y, latest) on the same image stay too
keep_ids=""
if [[ -n "$keep" ]]; then
    keep_ids="$(awk -v v="$keep" '{ n = split($1, a, ":"); if (a[n] == v) print $2 }' <<< "$refs" | sort -u)"
fi

failed=0
while read -r ref id; do
    [[ -n "$ref" ]] || continue
    if [[ -n "$keep" ]] && grep -qx "$id" <<< "$keep_ids"; then
        echo "keep     $ref"
        continue
    fi
    if (( dry )); then
        echo "would rm $ref"
    else
        echo "rm       $ref"
        docker image rm "$ref" >/dev/null || { echo "FAILED   $ref (in use by a container?)" >&2; failed=$((failed + 1)); }
    fi
done <<< "$refs"

[[ "$failed" -eq 0 ]]
