#!/usr/bin/env bash
set -euo pipefail
. "$(dirname "$0")/py.sh"

# Publishes the ed3k bootstrap node list on the web site: a node list source of ed3k
# bootstrap.md §3 (HTTPS URL + signer key), named in the update manifest.
#
# Steps:
#   1. every seed node exports its live contacts (scripts/ed3k-seed.local.py generate-bootstrap
#      --all-into); no seed script or no seed answers: the committed data/config/nodes.ed3knod
#   2. scripts/ed3k-merge-nodelists.py merges them (2 per site, 8 per block, 200 per family) and
#      signs with the source key ED3K_NODELIST_KEY of .env (§5: a key that signs lists only, never
#      a node key). Missing: a new one is made and appended to .env -- keep it: clients that added
#      the source as an ed3k:nodes link check lists against it.
#   3. uploads /pub/nodes.ed3knod, checks the served copy, rewrites only the "ed3kNodes" entry of
#      the live emuleqt-version.json: {link, url, key, created, nodes4, nodes6, sha256, size}.
#      The GUI's ed3k Kad page bootstraps from that link by default (Ed3kKadPanel).
#
# Clients refuse a fetched list older than ed3kNodeListMaxAgeDays (default 30) and §5 says a list
# SHOULD be remade daily: publish-release.sh runs this after each release; run it in between
# (cron) when releases are further apart.
#
# .env keys as for publish-release.sh: PUBLISH_SSH_USER/PASS/HOST, PUBLISH_REMOTE_PATH, optional
# PUBLISH_LOCAL_JSON; plus ED3K_NODELIST_KEY (64 hex). Needs jq, curl; ssh key login, else PUBLISH_SSH_PASS + sshpass.
#
# Usage: scripts/publish-ed3k-nodes.sh [--no-export] [--min N] [--dry-run]
#   --no-export  skip the seeds; publish the committed data/config/nodes.ed3knod, re-signed
#   --min N      contacts a seed needs to export (default 10)
#   --dry-run    build and print the entry; upload nothing

NO_EXPORT=0 MIN=10 DRY=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --no-export) NO_EXPORT=1; shift ;;
    --min)       MIN="$2"; shift 2 ;;
    --dry-run)   DRY=1; shift ;;
    *) echo "usage: $0 [--no-export] [--min N] [--dry-run]" >&2; exit 1 ;;
  esac
done

die() { echo "error: $*" >&2; exit 1; }

ROOT="$(git rev-parse --show-toplevel 2>/dev/null)" || die "not inside a git repository"
cd "$ROOT"

SEED_SCRIPT="scripts/ed3k-seed.local.py"
MERGE_SCRIPT="scripts/ed3k-merge-nodelists.py"
SHIPPED="data/config/nodes.ed3knod"
NAME="nodes.ed3knod"
URL="https://emule-qt.org/pub/${NAME}"

# --- .env: only PUBLISH_* and ED3K_NODELIST_KEY (same rules as publish-release.sh) ------
PUBLISH_SSH_USER="" PUBLISH_SSH_PASS="" PUBLISH_SSH_KEY="" PUBLISH_SSH_HOST="" PUBLISH_REMOTE_PATH="" PUBLISH_LOCAL_JSON=""
ED3K_NODELIST_KEY=""
ENV_FILE="$ROOT/.env"
[[ -f "$ENV_FILE" ]] || die "${ENV_FILE} not found"
while IFS= read -r line || [[ -n "$line" ]]; do
  line="${line#"${line%%[![:space:]]*}"}"
  [[ -z "$line" || "$line" == \#* || "$line" != *=* ]] && continue
  key="${line%%=*}"; val="${line#*=}"
  key="${key//[[:space:]]/}"
  [[ "$key" == PUBLISH_* || "$key" == ED3K_NODELIST_KEY ]] || continue
  [[ "$key" =~ ^[A-Za-z_][A-Za-z0-9_]*$ ]] || continue
  val="${val#"${val%%[![:space:]]*}"}"; val="${val%"${val##*[![:space:]]}"}"
  if [[ ${#val} -ge 2 && ( "$val" == \"*\" || "$val" == \'*\' ) ]]; then val="${val:1:${#val}-2}"; fi
  printf -v "$key" '%s' "$val"
done < "$ENV_FILE"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"; if [[ "$(type -t publish_ssh_close)" == function ]]; then publish_ssh_close; fi' EXIT
if [[ "$DRY" -eq 0 ]]; then
  for key in PUBLISH_SSH_USER PUBLISH_SSH_HOST PUBLISH_REMOTE_PATH; do
    [[ -n "${!key}" ]] || die "missing/empty in ${ENV_FILE}: ${key}"
  done
  # ssh key first, PUBLISH_SSH_PASS as the fallback: sets SSH_CMD
  source "$ROOT/scripts/lib/publish-ssh.sh"
  publish_ssh_setup || exit 1
fi
command -v jq >/dev/null || die "jq not installed"


# --- signing key ---------------------------------------------------------------
if [[ -z "$ED3K_NODELIST_KEY" ]]; then
  [[ "$DRY" -eq 0 ]] || die "no ED3K_NODELIST_KEY in ${ENV_FILE} (a real run makes one)"
  ED3K_NODELIST_KEY="$(od -An -tx1 -N32 /dev/urandom | tr -d ' \n')"
  printf '\n# ed3k node list source key (scripts/publish-ed3k-nodes.sh), Ed25519 seed, keep it\nED3K_NODELIST_KEY=%s\n' \
    "$ED3K_NODELIST_KEY" >> "$ENV_FILE"
  echo "note: made a new ED3K_NODELIST_KEY and appended it to ${ENV_FILE}"
fi
[[ "$ED3K_NODELIST_KEY" =~ ^[0-9a-fA-F]{64}$ ]] || die "ED3K_NODELIST_KEY must be 64 hex characters"
( umask 077; printf '%s' "$ED3K_NODELIST_KEY" > "$WORK/key.hex" )

# --- inputs: live seed exports, else the shipped list ------------------------------
INPUTS=()
if [[ "$NO_EXPORT" -eq 0 && -f "$SEED_SCRIPT" ]]; then
  echo "Exporting node lists from the seed nodes ..."
  mkdir -p "$WORK/seeds"
  if py "$SEED_SCRIPT" generate-bootstrap --all-into "$WORK/seeds" --min "$MIN"; then
    for f in "$WORK"/seeds/*.ed3knod; do [[ -f "$f" ]] && INPUTS+=("$f"); done
  else
    echo "warning: no seed node exported a list" >&2
  fi
fi
# the shipped list last: seeds' live contacts come first
[[ -f "$SHIPPED" ]] && INPUTS+=("$SHIPPED")
[[ "${#INPUTS[@]}" -gt 0 ]] || die "no node list to publish (no seed export, no ${SHIPPED})"

OUT="$WORK/$NAME"
py "$MERGE_SCRIPT" "${INPUTS[@]}" -o "$OUT" --key "$WORK/key.hex" \
  --comment "eMule Qt $(date -u +%Y-%m-%d)" || die "merge failed"
INFO="$(py "$MERGE_SCRIPT" --info "$OUT")" || die "could not read the merged list"
PUBKEY="$(jq -r .key <<< "$INFO")"
SHA="$(shasum -a 256 "$OUT" | awk '{print $1}')"
SIZE="$(wc -c < "$OUT" | tr -d ' ')"
LINK="ed3k:nodes?url=$(jq -rn --arg u "$URL" '$u | @uri')&key=${PUBKEY}"
ENTRY="$(jq -c --arg l "$LINK" --arg u "$URL" --arg s "$SHA" --argjson z "$SIZE" \
  '{link: $l, url: $u, key: .key, created: .created, nodes4: .nodes4, nodes6: .nodes6, sha256: $s, size: $z}' <<< "$INFO")"
echo "new entry: ${ENTRY}"
[[ "$DRY" -eq 0 ]] || exit 0

# --- upload ----------------------------------------------------------------------
REMOTE="${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}:${PUBLISH_REMOTE_PATH%/}"

echo "Uploading ${NAME} (sha256 ${SHA}) ..."
rsync -avz -e "$SSH_CMD" "$OUT" "${REMOTE}/${NAME}" || die "list upload failed"
curl -fsSL --retry 3 -o "$WORK/check.ed3knod" "${URL}?t=$(date +%s)" || die "uploaded list not reachable at ${URL}"
[[ "$(shasum -a 256 "$WORK/check.ed3knod" | awk '{print $1}')" == "$SHA" ]] || die "served list differs from the upload"

# pulled right before the push: CI's manifest job may have written since
echo "Pulling the live manifest ..."
rsync -az -e "$SSH_CMD" "${REMOTE}/emuleqt-version.json" "$WORK/manifest.json" \
  || die "could not download the live manifest"
jq --argjson e "$ENTRY" '.ed3kNodes = $e' "$WORK/manifest.json" > "$WORK/manifest.new"
mv "$WORK/manifest.new" "$WORK/manifest.json"
[[ -n "$PUBLISH_LOCAL_JSON" ]] && cp "$WORK/manifest.json" "$PUBLISH_LOCAL_JSON"
echo "Publishing the manifest ..."
rsync -az -e "$SSH_CMD" "$WORK/manifest.json" "${REMOTE}/emuleqt-version.json" \
  || die "manifest upload failed (the list is up; re-run)"
echo "Published $(jq -r '.nodes4 + .nodes6' <<< "$INFO") ed3k node(s) -> ${URL}"
echo "  source link: ${LINK}"
