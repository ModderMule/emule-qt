#!/usr/bin/env bash
set -euo pipefail

# Mirrors one eMuleQt release to SourceForge (https://sourceforge.net/projects/emule-qt/files/).
#
# Uploads the platform binaries, a source tarball (main repo only: submodules and
# libs/packmule are private and never go there), SHA256SUMS.txt, the eD2K/ed3k link
# lists when present and a README.md for the folder page, to
# /home/frs/project/emule-qt/vX.Y.Z/ via rsync over ssh, plus a root README.md
# (Files page) linking back to the website. Re-runs overwrite, so a
# retry is safe. With SF_API_KEY set it also picks the per-OS default download.
#
# Called by release.yml (job sourceforge, --assets = the build artifacts) and by
# sourceforge.yml (manual backfill/retry: assets fetched from the GitHub Release).
#
# Usage: scripts/publish-sourceforge.sh --tag vX.Y.Z [--assets DIR] [--dry-run]
#
# Environment (CI: repo secrets; locally: environment or SF_* keys in .env):
#   SF_USER              SourceForge login (required)
#   SF_SSH_KEY_FILE      private key whose public half is in SF Account > SSH Settings
#                        (default: ssh agent / ~/.ssh config)
#   SF_KNOWN_HOSTS_FILE  pinned frs.sourceforge.net host key (default: ~/.ssh/known_hosts)
#   SF_API_KEY           SF Account > Preferences > Release API Key (optional)
#   GITHUB_TOKEN         optional, raises the GitHub API rate limit
#   GITHUB_REPOSITORY    default ModderMule/emule-qt

SF_PROJECT="emule-qt"
SF_HOST="frs.sourceforge.net"
REPO="${GITHUB_REPOSITORY:-ModderMule/emule-qt}"

TAG=""
ASSETS_DIR=""
DRY_RUN=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --tag) TAG="${2:-}"; shift 2 ;;
    --assets) ASSETS_DIR="${2:-}"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    -h|--help) sed -n '4,24p' "$0"; exit 0 ;;
    *) echo "error: unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [[ ! "$TAG" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "error: --tag vMAJOR.MINOR.PATCH required (got '${TAG}')" >&2
  exit 2
fi
VERSION="${TAG#v}"

ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"

# SF_* keys from .env, environment wins (same parsing as publish-release.sh)
if [[ -f "$ROOT/.env" ]]; then
  while IFS= read -r line || [[ -n "$line" ]]; do
    line="${line#"${line%%[![:space:]]*}"}"
    [[ -z "$line" || "$line" == \#* || "$line" != *=* ]] && continue
    key="${line%%=*}"; key="${key//[[:space:]]/}"
    [[ "$key" =~ ^SF_[A-Z0-9_]+$ ]] || continue
    [[ -n "${!key:-}" ]] && continue
    val="${line#*=}"
    val="${val#"${val%%[![:space:]]*}"}"
    val="${val%"${val##*[![:space:]]}"}"
    if [[ ${#val} -ge 2 && ( "$val" == \"*\" || "$val" == \'*\' ) ]]; then
      val="${val:1:${#val}-2}"
    fi
    printf -v "$key" '%s' "$val"
  done < "$ROOT/.env"
fi
SF_USER="${SF_USER:-}"
SF_SSH_KEY_FILE="${SF_SSH_KEY_FILE:-}"
SF_KNOWN_HOSTS_FILE="${SF_KNOWN_HOSTS_FILE:-}"
SF_API_KEY="${SF_API_KEY:-}"

if [[ -z "$SF_USER" && "$DRY_RUN" -eq 0 ]]; then
  echo "error: SF_USER not set" >&2
  exit 1
fi

# Same list as release.yml's release job
PLATFORM_ASSETS=(
  "eMuleQt-v${VERSION}-linux-x86_64.tar.gz"
  "eMuleQt-v${VERSION}-linux-x86_64.AppImage"
  "eMuleQt-v${VERSION}-macOS-arm64.dmg"
  "eMuleQt-v${VERSION}-macOS-x86_64.dmg"
  "eMuleQt-v${VERSION}-win64.zip"
  "eMuleQt-v${VERSION}-win64-setup.exe"
)
# second pair: names up to v0.8.22
LINK_LISTS=(LINKS-ED2K.txt LINKS-ED3K.txt ED2K-LINKS.txt ED3K-LINKS.txt)
SRC_TARBALL="eMuleQt-v${VERSION}-src.tar.gz"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
STAGE="$WORK/${TAG}"   # rsync source dir: its name becomes the SF folder
mkdir -p "$STAGE"

run() {
  if [[ "$DRY_RUN" -eq 1 ]]; then
    printf 'dry-run:'; printf ' %q' "$@"; printf '\n'
  else
    "$@"
  fi
}

# --- collect binaries -------------------------------------------------------
if [[ -n "$ASSETS_DIR" ]]; then
  for f in "${PLATFORM_ASSETS[@]}" "${LINK_LISTS[@]}"; do
    if [[ -f "$ASSETS_DIR/$f" ]]; then cp "$ASSETS_DIR/$f" "$STAGE/"; fi
  done
else
  echo "Fetching GitHub Release ${TAG} assets from ${REPO}"
  auth=(-H "X-GitHub-Api-Version: 2022-11-28")
  if [[ -n "${GITHUB_TOKEN:-}" ]]; then auth+=(-H "Authorization: Bearer ${GITHUB_TOKEN}"); fi
  release_json="$WORK/release.json"
  curl -fsSL "${auth[@]}" -H "Accept: application/vnd.github+json" \
    "https://api.github.com/repos/${REPO}/releases/tags/${TAG}" -o "$release_json"
  for f in "${PLATFORM_ASSETS[@]}" "${LINK_LISTS[@]}"; do
    url="$(jq -r --arg n "$f" '.assets[] | select(.name == $n) | .browser_download_url' "$release_json")"
    [[ -z "$url" ]] && continue
    echo "  $f"
    curl -fsSL --retry 3 "$url" -o "$STAGE/$f"
  done
fi

missing=0
for f in "${PLATFORM_ASSETS[@]}"; do
  if [[ ! -f "$STAGE/$f" ]]; then
    echo "error: release asset missing: $f" >&2
    missing=1
  fi
done
[[ "$missing" -eq 0 ]] || exit 1

# --- source tarball: main repo only ------------------------------------------
# git archive leaves submodule paths as empty dirs; private trees must never ship
git -C "$ROOT" rev-parse -q --verify "refs/tags/${TAG}^{commit}" >/dev/null \
  || git -C "$ROOT" fetch -q --depth=1 origin "+refs/tags/${TAG}:refs/tags/${TAG}"
git -C "$ROOT" archive --format=tar.gz --prefix="eMuleQt-v${VERSION}/" \
  -o "$STAGE/$SRC_TARBALL" "$TAG"

private_paths=(libs/packmule libs/lockerup)
while IFS= read -r p; do private_paths+=("$p"); done \
  < <(git -C "$ROOT" config -f .gitmodules --get-regexp '^submodule\..*\.path$' | awk '{print $2}')
leaks="$(tar tzf "$STAGE/$SRC_TARBALL" | while IFS= read -r entry; do
  rel="${entry#"eMuleQt-v${VERSION}/"}"
  for p in "${private_paths[@]}"; do
    if [[ "$rel" == "$p/"?* ]]; then echo "$entry"; break; fi
  done
done)"
if [[ -n "$leaks" ]]; then
  echo "error: source tarball contains private paths:" >&2
  echo "$leaks" | head -20 >&2
  exit 1
fi

# --- checksums + folder README -----------------------------------------------
(
  cd "$STAGE"
  files=("${PLATFORM_ASSETS[@]}" "$SRC_TARBALL")
  if command -v sha256sum >/dev/null; then sha256sum "${files[@]}"; else shasum -a 256 "${files[@]}"; fi
) > "$STAGE/SHA256SUMS.txt"

gh_release="https://github.com/${REPO}/releases/tag/${TAG}"
WEBSITE="https://emule-qt.org/"
{
  echo "# eMule Qt ${TAG}"
  echo
  echo "Free, open-source file sharing client for ED2K, Kad, ed3k, BitTorrent, Usenet and file hosters."
  echo
  echo "Website, documentation and support: [emule-qt.org](${WEBSITE})"
  echo
  echo "| Platform | Download |"
  echo "| --- | --- |"
  echo "| Windows x64 (installer) | \`eMuleQt-v${VERSION}-win64-setup.exe\` |"
  echo "| Windows x64 (portable zip) | \`eMuleQt-v${VERSION}-win64.zip\` |"
  echo "| macOS 14.4+ (Apple silicon) | \`eMuleQt-v${VERSION}-macOS-arm64.dmg\` |"
  echo "| macOS 14.4+ (Intel) | \`eMuleQt-v${VERSION}-macOS-x86_64.dmg\` |"
  echo "| Linux x86_64 (AppImage) | \`eMuleQt-v${VERSION}-linux-x86_64.AppImage\` |"
  echo "| Linux x86_64 | \`eMuleQt-v${VERSION}-linux-x86_64.tar.gz\` |"
  echo "| Source code | \`${SRC_TARBALL}\` |"
  echo
  echo "Release notes and changelog: [${TAG} on GitHub](${gh_release})"
  echo
  echo "SHA-256 checksums: \`SHA256SUMS.txt\`"
} > "$STAGE/README.md"

# Files page root README: backlink to the website; no tag in it (backfills rewrite it)
ROOT_README="$WORK/root/README.md"
mkdir -p "$WORK/root"
{
  echo "# eMule Qt"
  echo
  echo "Free, open-source file sharing client for ED2K, Kad, ed3k, BitTorrent, Usenet and file hosters,"
  echo "for Windows, macOS and Linux."
  echo
  echo "**Website: [emule-qt.org](${WEBSITE})**: features, documentation, screenshots and support."
  echo
  echo "Downloads: pick the newest version folder below. Source code and issues:"
  echo "[GitHub](https://github.com/${REPO})"
} > "$ROOT_README"

echo "Staged for SourceForge:"
ls -l "$STAGE"

# --- upload ------------------------------------------------------------------
ssh_cmd=(ssh -o BatchMode=yes -o StrictHostKeyChecking=yes)
[[ -n "$SF_SSH_KEY_FILE" ]] && ssh_cmd+=(-i "$SF_SSH_KEY_FILE" -o IdentitiesOnly=yes)
[[ -n "$SF_KNOWN_HOSTS_FILE" ]] && ssh_cmd+=(-o "UserKnownHostsFile=$SF_KNOWN_HOSTS_FILE")

# trailing-slash-less source: rsync creates the one folder level ${TAG}/
run rsync -rtv --chmod=D755,F644 -e "${ssh_cmd[*]}" \
  "$STAGE" "${SF_USER:-SF_USER}@${SF_HOST}:/home/frs/project/${SF_PROJECT}/"
run rsync -tv --chmod=F644 -e "${ssh_cmd[*]}" \
  "$ROOT_README" "${SF_USER:-SF_USER}@${SF_HOST}:/home/frs/project/${SF_PROJECT}/README.md"

# --- default download per OS (Release API) -----------------------------------
set_default() {   # file, default...
  local file="$1"; shift
  local args=()
  for os in "$@"; do args+=(-d "default=${os}"); done
  local url="https://sourceforge.net/projects/${SF_PROJECT}/files/${TAG}/${file}"
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "dry-run: PUT ${url} default=$*"
    return
  fi
  # file listing lags the upload a little
  for attempt in 1 2 3 4 5 6; do
    # the key over stdin, not in the process list
    if printf '%s' "$SF_API_KEY" | curl -fsS -X PUT -H "Accept: application/json" --data-urlencode "api_key@-" "${args[@]}" "$url" >/dev/null; then
      echo "default for $* -> ${file}"
      return
    fi
    sleep $((attempt * 10))
  done
  echo "warning: could not set default download for $* (${file})" >&2
}

if [[ -n "$SF_API_KEY" || "$DRY_RUN" -eq 1 ]]; then
  set_default "eMuleQt-v${VERSION}-win64-setup.exe" windows
  set_default "eMuleQt-v${VERSION}-macOS-arm64.dmg" mac
  set_default "eMuleQt-v${VERSION}-linux-x86_64.AppImage" linux
  set_default "$SRC_TARBALL" bsd solaris others
else
  echo "SF_API_KEY not set: default downloads unchanged"
fi

echo "Done: https://sourceforge.net/projects/${SF_PROJECT}/files/${TAG}/"
