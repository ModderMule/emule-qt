#!/usr/bin/env bash
set -euo pipefail
. "$(dirname "$0")/py.sh"

# Interactive release helper for eMuleQt.
#
# Reads the current version from CMakeLists.txt (the VERSION field), suggests the
# next patch version (Enter accepts it) or tags the current one as-is if typed. When a new version is chosen
# it delegates the multi-file version bump to scripts/bump-version.sh (which
# keeps CMakeLists.txt, config_win.h and vcpkg.json in lockstep -- everything
# else derives its version from those), then creates a release commit +
# annotated git tag and pushes both.
#
# The update manifest that shipped clients poll (src/gui/app/VersionChecker.cpp
# fetches https://emule-qt.org/pub/emuleqt-version.json) is NOT written here: the
# `manifest` job of release.yml runs scripts/update-manifest.sh once the GitHub
# Release has its assets, so a version is only announced when it can be
# downloaded. It needs the PUBLISH_SSH_* repo secrets (see update-manifest.sh).
#
# Before tagging it also downloads the GeoLite2-Country database via
# scripts/fetch-geoip.sh (MAXMIND_ACCOUNT_ID / MAXMIND_LICENSE_KEY in .env) and
# rsyncs it next to the manifest; release.yml's geoip job fetches it from
# https://emule-qt.org/pub/ and checks it against the SHA-256 the tag message
# carries. CI has no MaxMind credentials.
#
# The hoster resolver (resolver.zip) goes the same way: built here by
# scripts/build-hoster-resolver.sh from the JDownloader sources (JD_DIR in .env or
# the environment, default /Volumes/MySSD/Coding/Java), rsynced to /pub/ and its
# SHA-256 put in the tag. Every JD SVN tree found there is svn-updated first.
# CI has no JD sources. The release bundles ship none for now (release.yml: resolver: false,
# BUNDLE_RESOLVER=0 below): the core fetches it via the manifest's "hosterResolver" entry
# once a hoster link wants it. The last step here, scripts/publish-resolver.sh (with build:
# svn update + compile), publishes it as resolver-r<rev>.zip right after the tag push.
#
# The ed3k core (libs/packmule, the private ModderMule/packmule) is pinned for CI
# in scripts/packmule.ref: its HEAD must be pushed, and is written there and
# committed with the release. CI checks out that commit with PACKMULE_TOKEN.
#
# The ed3k node list every bundle ships (data/config/nodes.ed3knod, bootstrap.md §1 source 5)
# is exported right before the release commit by scripts/ed3k-seed.local.py generate-bootstrap:
# a random seed node from scripts/ed3k-seeds.local.json signs its live contacts. A failed
# export (or no script) keeps the committed file; the release goes on.
# The eD2K Kad list (data/config/nodes.dat) is refreshed there too when its last commit is
# older than a week: scripts/update-kad-nodes.py takes it from ~/eMuleQt/Config and writes
# MFC's bootstrap edition, without UDP keys and our IP. A failure keeps the committed file.
# After the tag push scripts/publish-ed3k-nodes.sh exports every seed's contacts, signs the
# merged list with the source key (ED3K_NODELIST_KEY in .env), uploads /pub/nodes.ed3knod and
# names it in the manifest's "ed3kNodes" (default first contact of the GUI's ed3k Kad page).
# scripts/publish-openapi.sh then refreshes the REST API description and playground on the web
# site (/pub/api/: docs/openapi.json with the new version).
# Last, scripts/clean-docker.sh -k <version> removes local eMuleQt Docker images of older releases.
#
# Tags use the vMAJOR.MINOR.PATCH form to match existing tags (v0.1.6, ...).
#
# Requires these keys in the project-root .env (gitignored):
#   PUBLISH_SSH_USER     ssh user on the webserver
#   PUBLISH_SSH_PASS     optional: ssh password, used when key login fails (needs sshpass)
#   PUBLISH_SSH_KEY      optional: ssh identity file; default: ssh's own keys and agent
#   PUBLISH_SSH_HOST     webserver hostname
#   PUBLISH_REMOTE_PATH  remote directory that serves /pub/
#   PUBLISH_LOCAL_JSON   local copy of emuleqt-version.json (--publish-only)
# and optionally
#   JD_DIR               dir holding the JDownloader, AppWorkUtils, JDBrowser and
#                        MyJDownloaderClient SVN trees (an environment JD_DIR wins)
# and jq (brew install jq); sshpass only for the password fallback (brew install hudochenkov/sshpass/sshpass).
#
# Pushing the tag triggers .github/workflows/release.yml, which restarts itself
# on main (a build there shares its caches with the next release), verifies the
# tag matches CMakeLists.txt, builds Linux/macOS/Windows (by calling the per-OS
# workflows) and publishes the GitHub Release -- with the platform archives and a
# SHA256SUMS.txt attached -- and then publishes the update manifest.
# Nothing needs to be started by hand.
# SourceForge mirror off (release.yml job commented out); manual only:
# Actions -> SourceForge (sourceforge.yml, scripts/publish-sourceforge.sh).
#
# Usage: scripts/publish-release.sh [--publish-only] [--no-build] [--skip-resolver] [--skip-ed3k-nodes]
#                                   [--update-i2p-trackers]
#
#   --publish-only   Skip the whole git side (no bump, no commit, no tag, no push)
#                    and do what CI's manifest job does, for the version already in
#                    CMakeLists.txt: pull the live manifest, fill it from the GitHub
#                    release of that tag (must be published already) plus the
#                    GeoLite2/resolver files on /pub/ (checked against the tag) and
#                    upload it. The fallback when the CI secrets are missing or the
#                    job failed.
#   --no-build       Skip the JD svn update and the resolver compile; publish the
#                    resolver.zip left in build/hoster-resolver by the last build.
#   --skip-resolver  Leave the resolver alone: no build, no upload, no publish-resolver.sh
#                    (the manifest keeps its entry).
#   --skip-ed3k-nodes Keep data/config/nodes.ed3knod as committed; no export from a seed node,
#                    no scripts/publish-ed3k-nodes.sh.
#   --update-i2p-trackers  Refresh the default I2P trackers (scripts/update-i2p-trackers.py)
#                    into the release commit. A failed refresh warns and keeps the list.

# --- arguments --------------------------------------------------------------
PUBLISH_ONLY=0
NO_BUILD=0
SKIP_RESOLVER=0
SKIP_ED3K_NODES=0
UPDATE_I2P_TRACKERS=0
for arg in "$@"; do
  case "$arg" in
    --publish-only) PUBLISH_ONLY=1 ;;
    --no-build)      NO_BUILD=1 ;;
    --skip-resolver) SKIP_RESOLVER=1 ;;
    --skip-ed3k-nodes) SKIP_ED3K_NODES=1 ;;
    --update-i2p-trackers) UPDATE_I2P_TRACKERS=1 ;;
    *) echo "usage: $0 [--publish-only] [--no-build] [--skip-resolver] [--skip-ed3k-nodes] [--update-i2p-trackers]" >&2; exit 1 ;;
  esac
done
if [[ "$PUBLISH_ONLY" -eq 1 && "$UPDATE_I2P_TRACKERS" -eq 1 ]]; then
  echo "error: --update-i2p-trackers needs a release commit; not with --publish-only" >&2
  exit 1
fi

# --- locate repo root -------------------------------------------------------
if ! ROOT="$(git rev-parse --show-toplevel 2>/dev/null)"; then
  echo "error: not inside a git repository" >&2
  exit 1
fi
cd "$ROOT"

# --- guard: clean working tree ---------------------------------------------
# Only matters when we are about to commit/tag; --publish-only never touches git.
if [[ "$PUBLISH_ONLY" -eq 0 && -n "$(git status --porcelain)" ]]; then
  echo "error: working tree has uncommitted changes; commit or stash them first" >&2
  git status --short >&2
  exit 1
fi

# --- guard: no private config files in the release ---------------------------
# CI bundles data/config from the tag, so a committed preferences.yml, known.met,
# cryptkey.dat, ... would ship to every user. Denylist: scripts/private-config.txt
# (the bundlers check their staged config/ against it too).
if ! git ls-files -- data/config | bash scripts/check-private-config.sh -; then
  echo "  remove them: git rm --cached <file>  (and commit)" >&2
  exit 1
fi

# --- guard: specialdlp submodule is pushed ------------------------------------
# CI checks out the recorded commit of external/specialdlp (ModderMule/specialdlp);
# one that only exists locally fails every platform build after the tag push.
DLP_DIR="external/specialdlp"
if [[ ! -f "$DLP_DIR/CMakeLists.txt" ]]; then
  echo "error: ${DLP_DIR} is missing -- run: git submodule update --init" >&2
  exit 1
fi
if [[ "$PUBLISH_ONLY" -eq 0 ]]; then
  DLP_COMMIT="$(git rev-parse "HEAD:${DLP_DIR}" 2>/dev/null || true)"
  if [[ -z "$DLP_COMMIT" ]]; then
    echo "error: ${DLP_DIR} is not recorded as a submodule in HEAD (git add it first)" >&2
    exit 1
  fi
  if ! git -C "$DLP_DIR" fetch --quiet origin; then
    echo "error: could not fetch ${DLP_DIR} from its origin" >&2
    exit 1
  fi
  if [[ -z "$(git -C "$DLP_DIR" branch -r --contains "$DLP_COMMIT" 2>/dev/null)" ]]; then
    echo "error: ${DLP_DIR} commit ${DLP_COMMIT:0:12} is not pushed to its origin" >&2
    echo "  push it first:  git -C ${DLP_DIR} push origin HEAD:master" >&2
    exit 1
  fi
fi

# --- guard: packmule is pushed ----------------------------------------------
# CI checks out scripts/packmule.ref; a commit that only exists locally fails
# every platform build after the tag push.
PM_DIR="libs/packmule"
PM_REF_FILE="scripts/packmule.ref"
ED3K_SEED_SCRIPT="scripts/ed3k-seed.local.py"
ED3K_NODES_FILE="data/config/nodes.ed3knod"
KAD_NODES_FILE="data/config/nodes.dat"
KAD_NODES_MAX_AGE_DAYS=7
PM_COMMIT=""
if [[ "$PUBLISH_ONLY" -eq 0 ]]; then
  if [[ ! -f "$PM_DIR/Cargo.toml" ]]; then
    echo "error: ${PM_DIR} is missing (clone ModderMule/packmule there)" >&2
    exit 1
  fi
  if [[ -n "$(git -C "$PM_DIR" status --porcelain)" ]]; then
    echo "error: ${PM_DIR} has uncommitted changes; commit and push them first" >&2
    exit 1
  fi
  PM_COMMIT="$(git -C "$PM_DIR" rev-parse HEAD)"
  if ! git -C "$PM_DIR" fetch --quiet origin; then
    echo "error: could not fetch ${PM_DIR} from its origin" >&2
    exit 1
  fi
  if [[ -z "$(git -C "$PM_DIR" branch -r --contains "$PM_COMMIT" 2>/dev/null)" ]]; then
    echo "error: ${PM_DIR} commit ${PM_COMMIT:0:12} is not pushed to its origin" >&2
    echo "  push it first:  git -C ${PM_DIR} push origin HEAD:main" >&2
    exit 1
  fi
fi

BRANCH="$(git rev-parse --abbrev-ref HEAD)"
REMOTE="origin"

# --- load publish settings from .env ----------------------------------------
# Validated up front, before anything is committed/tagged/pushed, so a
# misconfigured .env can never leave a half-finished release behind.
PUBLISH_SSH_USER=""
PUBLISH_SSH_PASS=""
PUBLISH_SSH_KEY=""
PUBLISH_SSH_HOST=""
PUBLISH_REMOTE_PATH=""
PUBLISH_LOCAL_JSON=""

ENV_FILE="$ROOT/.env"
if [[ ! -f "$ENV_FILE" ]]; then
  echo "error: ${ENV_FILE} not found (needed for the publish step)" >&2
  exit 1
fi

# Same KEY=VALUE semantics as loadEnvFile() in tests/TestHelpers.h: skip blanks
# and '#' comments, split on the first '=', trim surrounding whitespace, strip
# one pair of matching quotes. Only
# PUBLISH_* keys and JD_DIR are imported -- .env also holds SMTP credentials that
# have no business in this script's environment.
JD_DIR_ENV="${JD_DIR:-}"
while IFS= read -r line || [[ -n "$line" ]]; do
  line="${line#"${line%%[![:space:]]*}"}"
  [[ -z "$line" || "$line" == \#* ]] && continue
  [[ "$line" != *=* ]] && continue
  key="${line%%=*}"
  val="${line#*=}"
  key="${key//[[:space:]]/}"
  [[ "$key" == PUBLISH_* || "$key" == JD_DIR ]] || continue
  [[ "$key" =~ ^[A-Za-z_][A-Za-z0-9_]*$ ]] || continue
  val="${val#"${val%%[![:space:]]*}"}"
  val="${val%"${val##*[![:space:]]}"}"
  # a quoted value keeps its spaces, not its quotes
  if [[ ${#val} -ge 2 && ( "$val" == \"*\" || "$val" == \'*\' ) ]]; then
    val="${val:1:${#val}-2}"
  fi
  printf -v "$key" '%s' "$val"
done < "$ENV_FILE"

MISSING=()
for key in PUBLISH_SSH_USER PUBLISH_SSH_HOST \
           PUBLISH_REMOTE_PATH PUBLISH_LOCAL_JSON; do
  [[ -n "${!key}" ]] || MISSING+=("$key")
done
if [[ "${#MISSING[@]}" -gt 0 ]]; then
  echo "error: missing/empty in ${ENV_FILE}: ${MISSING[*]}" >&2
  exit 1
fi

if [[ ! -f "$PUBLISH_LOCAL_JSON" ]]; then
  echo "error: PUBLISH_LOCAL_JSON does not exist: ${PUBLISH_LOCAL_JSON}" >&2
  exit 1
fi

# hoster resolver sources (scripts/build-hoster-resolver.sh)
JD_SRC="${JD_DIR_ENV:-${JD_DIR:-/Volumes/MySSD/Coding/Java}}"
JD_REPOS=()
for p in JDownloader AppWorkUtils JDBrowser MyJDownloaderClient; do
  [[ -d "$JD_SRC/$p/.svn" ]] && JD_REPOS+=("$JD_SRC/$p")
done
RESOLVER_ZIP="$ROOT/build/hoster-resolver/resolver.zip"
# 1: build the resolver before the tag, upload it as /pub/resolver.zip and put its SHA in the
# tag, for bundles (set together with release.yml's commented "resolver:" lines). 0: bundles
# ship none; publish-resolver.sh builds and publishes it as the last step.
BUNDLE_RESOLVER=0
DO_RESOLVER=0
[[ "$PUBLISH_ONLY" -eq 0 && "$SKIP_RESOLVER" -eq 0 ]] && DO_RESOLVER=1
if [[ "$DO_RESOLVER" -eq 1 && "$NO_BUILD" -eq 1 && ! -f "$RESOLVER_ZIP" ]]; then
  echo "error: --no-build needs an existing ${RESOLVER_ZIP} (run scripts/build-hoster-resolver.sh)" >&2
  exit 1
fi
if [[ "$DO_RESOLVER" -eq 1 && "$NO_BUILD" -eq 0 && ( ${#JD_REPOS[@]} -eq 0 || ! -d "$JD_SRC/JDownloader/src" ) ]]; then
  echo "error: JDownloader sources not found at ${JD_SRC} (set JD_DIR in .env)" >&2
  exit 1
fi
if [[ "$DO_RESOLVER" -eq 1 && "$NO_BUILD" -eq 0 ]] && ! command -v svn >/dev/null 2>&1; then
  echo "error: svn not installed (needed to update the JD sources)" >&2
  echo "  brew install subversion" >&2
  exit 1
fi

if ! command -v jq >/dev/null 2>&1; then
  echo "error: jq not installed (needed to rewrite the version manifest)" >&2
  echo "  brew install jq" >&2
  exit 1
fi

# ssh key first, PUBLISH_SSH_PASS as the fallback: sets SSH_CMD for every rsync below
source "$ROOT/scripts/lib/publish-ssh.sh"
trap publish_ssh_close EXIT   # first: a setup that fails half way leaves nothing
publish_ssh_setup || exit 1

# --- derive the GitHub owner/repo slug from the remote ----------------------
# The remote URL may embed credentials (https://user:token@github.com/...).
# Everything up to and including '@' is dropped so a token can never end up in
# the published manifest.
slug="$(git remote get-url "$REMOTE")"
slug="${slug%.git}"
slug="${slug##*@}"
slug="${slug#https://}"
slug="${slug#http://}"
slug="${slug#github.com[:/]}"
if [[ ! "$slug" =~ ^[^/:]+/[^/:]+$ ]]; then
  echo "error: could not derive owner/repo from ${REMOTE} remote" >&2
  exit 1
fi
SLUG="$slug"

# --- current version + suggested next patch bump ---------------------------
CURRENT="$(grep -m1 '^ *VERSION [0-9]' CMakeLists.txt | grep -oE '[0-9]+\.[0-9]+\.[0-9]+')"
if [[ -z "$CURRENT" ]]; then
  echo "error: could not read VERSION from CMakeLists.txt" >&2
  exit 1
fi

# suggest patch+1
suggest="$CURRENT"
if [[ "$CURRENT" =~ ^([0-9]+)\.([0-9]+)\.([0-9]+)$ ]]; then
  suggest="${BASH_REMATCH[1]}.${BASH_REMATCH[2]}.$(( BASH_REMATCH[3] + 1 ))"
fi

echo "Current version: ${CURRENT}"
echo "Branch:          ${BRANCH} (remote: ${REMOTE} -> ${SLUG})"
echo

# --- pick the version -------------------------------------------------------
if [[ "$PUBLISH_ONLY" -eq 1 ]]; then
  NEW="$CURRENT"
  TAG="v${NEW}"
  # The manifest points at the release page for this tag, so it has to exist.
  if ! git rev-parse -q --verify "refs/tags/${TAG}" >/dev/null; then
    echo "error: --publish-only needs tag ${TAG} to exist already; run without it to create one" >&2
    exit 1
  fi
  echo "Publish-only: republishing the manifest for ${TAG} (no git changes)."
  echo
else
  echo "Press Enter to bump to ${suggest}, or type a version"
  echo "(${CURRENT} tags the current version as-is)."
  echo

  read -r -p "New version [${suggest}]: " NEW
  NEW="${NEW:-$suggest}"
  # normalize away a leading 'v'
  NEW="${NEW#v}"

  if [[ ! "$NEW" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "error: '${NEW}' is not a valid MAJOR.MINOR.PATCH version" >&2
    exit 1
  fi

  TAG="v${NEW}"
  if git rev-parse -q --verify "refs/tags/${TAG}" >/dev/null; then
    echo "error: tag ${TAG} already exists" >&2
    exit 1
  fi
fi

RELEASE_URL="https://github.com/${SLUG}/releases/tag/${TAG}"

# --- bump version files if a new version was chosen -------------------------
BUMPED=0
if [[ "$PUBLISH_ONLY" -eq 0 && "$NEW" != "$CURRENT" ]]; then
  echo
  echo "Bumping version files ${CURRENT} -> ${NEW} via scripts/bump-version.sh ..."
  scripts/bump-version.sh "$NEW"
  BUMPED=1
fi

# --- pin packmule for CI ------------------------------------------------------
# BUMPED also means "files changed": the abort paths revert, the commit step commits
PM_PIN_CHANGED=0
if [[ "$PUBLISH_ONLY" -eq 0 && "$(tr -d '[:space:]' < "$PM_REF_FILE" 2>/dev/null)" != "$PM_COMMIT" ]]; then
  echo "$PM_COMMIT" > "$PM_REF_FILE"
  PM_PIN_CHANGED=1
  BUMPED=1
fi

# --- age of the bundled Kad nodes.dat -----------------------------------------
# by last commit: a checkout resets the mtime
KAD_NODES_AGE_DAYS=0
UPDATE_KAD_NODES=0
if [[ "$PUBLISH_ONLY" -eq 0 ]]; then
  KAD_NODES_TIME="$(git log -1 --format=%ct -- "$KAD_NODES_FILE")"
  KAD_NODES_AGE=$(( $(date +%s) - ${KAD_NODES_TIME:-0} ))
  KAD_NODES_AGE_DAYS=$(( KAD_NODES_AGE / 86400 ))
  [[ "$KAD_NODES_AGE" -gt $(( KAD_NODES_MAX_AGE_DAYS * 86400 )) ]] && UPDATE_KAD_NODES=1
fi

# --- confirm ----------------------------------------------------------------
echo
echo "About to:"
if [[ "$PUBLISH_ONLY" -eq 1 ]]; then
  echo "  git      : (nothing -- --publish-only, reusing existing tag ${TAG})"
else
  if [[ "$BUMPED" -eq 1 ]]; then
    what=()
    [[ "$NEW" != "$CURRENT" ]] && what+=("version files -> ${NEW}")
    [[ "$PM_PIN_CHANGED" -eq 1 ]] && what+=("${PM_REF_FILE} -> ${PM_COMMIT:0:12}")
    echo "  commit   : release: ${TAG}   ($(IFS=,; echo "${what[*]}" | sed 's/,/, /g'))"
  else
    echo "  commit   : (none -- tagging existing HEAD at version ${CURRENT})"
  fi
  echo "  geoip    : scripts/fetch-geoip.sh -> rsync to ${PUBLISH_REMOTE_PATH}"
  if [[ "$SKIP_RESOLVER" -eq 1 ]]; then
    echo "  resolver : (skipped -- --skip-resolver; the manifest keeps its entry)"
  elif [[ "$BUNDLE_RESOLVER" -eq 0 ]]; then
    echo "  resolver : (after the push, see 'hoster')"
  elif [[ "$NO_BUILD" -eq 1 ]]; then
    echo "  resolver : existing ${RESOLVER_ZIP#"$ROOT"/} ($(date -r "$RESOLVER_ZIP" '+%Y-%m-%d %H:%M'), --no-build) -> rsync to ${PUBLISH_REMOTE_PATH}"
  else
    echo "  jd svn   : svn update ${JD_REPOS[*]##*/}"
    echo "  resolver : scripts/build-hoster-resolver.sh (${JD_SRC}) -> rsync to ${PUBLISH_REMOTE_PATH}"
  fi
  if [[ "$SKIP_ED3K_NODES" -eq 1 ]]; then
    echo "  ed3k     : (skipped -- --skip-ed3k-nodes; ${ED3K_NODES_FILE} as committed)"
  elif [[ -f "$ED3K_SEED_SCRIPT" ]]; then
    echo "  ed3k     : ${ED3K_SEED_SCRIPT} generate-bootstrap -> ${ED3K_NODES_FILE} (in the release commit)"
    echo "             then scripts/publish-ed3k-nodes.sh -> /pub/nodes.ed3knod + manifest \"ed3kNodes\""
  else
    echo "  ed3k     : (no ${ED3K_SEED_SCRIPT}; ${ED3K_NODES_FILE} as committed)"
  fi
  if [[ "$UPDATE_KAD_NODES" -eq 1 ]]; then
    echo "  kad      : scripts/update-kad-nodes.py -> ${KAD_NODES_FILE} (${KAD_NODES_AGE_DAYS} days old; in the release commit)"
  else
    echo "  kad      : ${KAD_NODES_FILE} as committed (${KAD_NODES_AGE_DAYS} days old)"
  fi
  [[ "$UPDATE_I2P_TRACKERS" -eq 1 ]] && echo "  i2p      : scripts/update-i2p-trackers.py (in the release commit)"
  echo "  packmule : ${PM_COMMIT:0:12} (CI checks out ${PM_REF_FILE})"
  echo "  tag      : ${TAG}  (annotated, carries the GeoLite2 + resolver SHA-256)"
  echo "  push     : ${REMOTE} ${BRANCH}  and  ${REMOTE} ${TAG}"
fi
if [[ "$PUBLISH_ONLY" -eq 1 ]]; then
  echo "  manifest : pull ${PUBLISH_SSH_HOST}:${PUBLISH_REMOTE_PATH} -> ${PUBLISH_LOCAL_JSON}"
  echo "             fill from ${RELEASE_URL} + /pub/ GeoLite2 + resolver"
  echo "  publish  : rsync -> ${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}:${PUBLISH_REMOTE_PATH}"
else
  echo "  manifest : (by CI after the build -- release.yml job 'manifest')"
  echo "  rest api : scripts/publish-openapi.sh -> /pub/api/ (openapi.json + playground)"
  if [[ "$DO_RESOLVER" -eq 1 ]]; then
    if [[ "$NO_BUILD" -eq 1 || "$BUNDLE_RESOLVER" -eq 1 ]]; then
      echo "  hoster   : scripts/publish-resolver.sh --no-build (existing zip -> manifest hosterResolver)"
    else
      echo "  hoster   : scripts/publish-resolver.sh (jd svn update ${JD_REPOS[*]##*/}, build, upload, manifest hosterResolver)"
    fi
  fi
fi
echo
read -r -p "Proceed? [y/N]: " CONFIRM
if [[ ! "$CONFIRM" =~ ^[Yy]$ ]]; then
  echo "aborted"
  if [[ "$BUMPED" -eq 1 ]]; then
    echo "reverting version files"
    git checkout -- .
  fi
  exit 1
fi

# --- GeoLite2 database --------------------------------------------------------
# Fetched here because CI has no MaxMind credentials. Uploaded before the tag
# push: release.yml's geoip job downloads it within seconds of the push.
abort_before_tag() {
  echo "error: $1 -- nothing committed, tagged or pushed" >&2
  if [[ "$BUMPED" -eq 1 ]]; then
    echo "reverting version files" >&2
    git checkout -- .
  fi
  exit 1
}

GEOIP_SHA=""
if [[ "$PUBLISH_ONLY" -eq 0 ]]; then
  GEOIP_DB="$ROOT/data/config/GeoLite2-Country.mmdb"
  scripts/fetch-geoip.sh || abort_before_tag "GeoLite2 download failed"
  GEOIP_SHA="$(shasum -a 256 "$GEOIP_DB" | awk '{print $1}')"
  [[ "$GEOIP_SHA" =~ ^[0-9a-f]{64}$ ]] || abort_before_tag "could not hash ${GEOIP_DB}"

  echo "Uploading GeoLite2-Country.mmdb (sha256 ${GEOIP_SHA}) ..."
  if ! rsync -avz -e "$SSH_CMD" \
         "$GEOIP_DB" \
         "${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}:${PUBLISH_REMOTE_PATH}"; then
    abort_before_tag "GeoLite2 upload failed"
  fi
fi

# --- hoster resolver ----------------------------------------------------------
# Built here because CI has no JD sources; same upload-then-tag order as GeoLite2.
RESOLVER_SHA=""
if [[ "$DO_RESOLVER" -eq 1 && "$BUNDLE_RESOLVER" -eq 1 && "$NO_BUILD" -eq 0 ]]; then
  for repo in "${JD_REPOS[@]}"; do
    echo "svn update ${repo} ..."
    svn update --non-interactive --accept postpone "$repo" || abort_before_tag "svn update failed for ${repo}"
    # conflicts are postponed with exit 0: text (col 1), property (col 2), tree (col 7)
    if svn status "$repo" | grep -qE '^(C|.C|.{6}C)'; then
      svn status "$repo" | grep -E '^(C|.C|.{6}C)' >&2
      abort_before_tag "svn update left conflicts in ${repo} (resolve them first)"
    fi
  done
  echo "Building the hoster resolver from ${JD_SRC} ..."
  scripts/build-hoster-resolver.sh "$JD_SRC" "$ROOT/build/hoster-resolver" \
    || abort_before_tag "hoster resolver build failed"
fi
if [[ "$DO_RESOLVER" -eq 1 && "$BUNDLE_RESOLVER" -eq 1 ]]; then
  RESOLVER_SHA="$(shasum -a 256 "$RESOLVER_ZIP" | awk '{print $1}')"
  [[ "$RESOLVER_SHA" =~ ^[0-9a-f]{64}$ ]] || abort_before_tag "could not hash ${RESOLVER_ZIP}"

  echo "Uploading resolver.zip (sha256 ${RESOLVER_SHA}) ..."
  if ! rsync -avz -e "$SSH_CMD" \
         "$RESOLVER_ZIP" \
         "${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}:${PUBLISH_REMOTE_PATH}"; then
    abort_before_tag "resolver upload failed"
  fi
fi

# --- ed3k node list -----------------------------------------------------------
# Last step before the commit: nothing after it aborts, so no stray file is left behind.
if [[ "$PUBLISH_ONLY" -eq 0 && "$SKIP_ED3K_NODES" -eq 0 ]]; then
  if [[ -f "$ED3K_SEED_SCRIPT" ]]; then
    echo "Exporting the ed3k node list from a seed node ..."
    if py "$ED3K_SEED_SCRIPT" generate-bootstrap --out "$ED3K_NODES_FILE"; then
      # the release commit carries it, also when only tagging the current version
      [[ -n "$(git status --porcelain -- "$ED3K_NODES_FILE")" ]] && BUMPED=1
    else
      echo "warning: no seed node could export a node list; ${ED3K_NODES_FILE} stays as committed" >&2
    fi
  else
    echo "note: no ${ED3K_SEED_SCRIPT}; ${ED3K_NODES_FILE} stays as committed"
  fi
fi

# --- eD2K Kad nodes.dat -------------------------------------------------------
if [[ "$UPDATE_KAD_NODES" -eq 1 ]]; then
  echo "Updating the bundled Kad nodes.dat ..."
  if py scripts/update-kad-nodes.py; then
    [[ -n "$(git status --porcelain -- "$KAD_NODES_FILE")" ]] && BUMPED=1
  else
    echo "warning: ${KAD_NODES_FILE} not updated; the committed file stays" >&2
  fi
fi

# --- default I2P trackers -----------------------------------------------------
if [[ "$UPDATE_I2P_TRACKERS" -eq 1 ]]; then
  echo "Updating the default I2P trackers ..."
  if py scripts/update-i2p-trackers.py; then
    [[ -n "$(git status --porcelain -- src/core/prefs/Preferences.cpp)" ]] && BUMPED=1
  else
    echo "warning: I2P trackers not updated; the committed list stays" >&2
  fi
fi

# --- commit / tag / push ----------------------------------------------------
if [[ "$PUBLISH_ONLY" -eq 0 ]]; then
  if [[ "$BUMPED" -eq 1 ]]; then
    git add -A
    git commit -m "release: ${TAG}"
  fi
  # release.yml's geoip job reads these lines to verify the hosted files
  # the tag push only re-dispatches release.yml onto main, to keep build caches warm
  SHA_LINES="GeoLite2-Country-SHA256: ${GEOIP_SHA}"
  [[ -n "$RESOLVER_SHA" ]] && SHA_LINES+=$'\n'"Hoster-Resolver-SHA256: ${RESOLVER_SHA}"
  git tag -a "${TAG}" -m "Release ${TAG}" -m "$SHA_LINES"
  git push "${REMOTE}" "${BRANCH}"
  git push "${REMOTE}" "${TAG}"

  echo
  echo "Released ${TAG}."
fi

# --- update manifest ----------------------------------------------------------
# A normal release stops here: release.yml's manifest job announces the version
# once the assets exist.
if [[ "$PUBLISH_ONLY" -eq 0 ]]; then
  echo
  echo "The tag push started the release build for all platforms (a short dispatch"
  echo "run on the tag, then the build as a second 'Release ${TAG}' run on main):"
  echo "  https://github.com/${SLUG}/actions/workflows/release.yml"
  echo "It publishes the release (with assets) at ${RELEASE_URL} and then the"
  echo "update manifest. Without the PUBLISH_SSH_* repo secrets that last job only"
  echo "warns -- run: scripts/publish-release.sh --publish-only"

  # last step: bundles ship no resolver.zip, so build it and name it in the manifest now
  # (built already when bundled); the release is out either way, so a failure only warns
  if [[ "$DO_RESOLVER" -eq 1 ]]; then
    RES_ARGS=()
    [[ "$NO_BUILD" -eq 1 || "$BUNDLE_RESOLVER" -eq 1 ]] && RES_ARGS+=(--no-build)
    echo
    scripts/publish-resolver.sh ${RES_ARGS[@]+"${RES_ARGS[@]}"} \
      || echo "warning: resolver not published -- run: scripts/publish-resolver.sh ${RES_ARGS[*]-}" >&2
  fi
  # the web site's node list (manifest "ed3kNodes"); a failure only warns
  if [[ "$SKIP_ED3K_NODES" -eq 0 ]]; then
    echo
    scripts/publish-ed3k-nodes.sh \
      || echo "warning: ed3k node list not published -- run: scripts/publish-ed3k-nodes.sh" >&2
  fi
  # REST API description + playground on the web site; a failure only warns
  echo
  scripts/publish-openapi.sh \
    || echo "warning: openapi.json not published -- run: scripts/publish-openapi.sh" >&2
  # local Docker images of older releases; CI builds the new one, so keep only its version
  echo
  scripts/clean-docker.sh -k "${NEW}" \
    || echo "warning: old Docker images not removed -- run: scripts/clean-docker.sh -k ${NEW}" >&2
  exit 0
fi

# --publish-only: the same as CI's manifest job, from local tools
REMOTE_JSON="${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}:${PUBLISH_REMOTE_PATH%/}/emuleqt-version.json"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"; publish_ssh_close' EXIT

# Pull first: the live copy may carry entries CI wrote since the last local run.
echo "Pulling the live manifest ..."
rsync -az -e "$SSH_CMD" "$REMOTE_JSON" "$WORK/manifest.json" \
  || { echo "error: could not download ${REMOTE_JSON}" >&2; exit 1; }

# GeoLite2 + resolver as served on /pub/, checked against the SHA lines of the tag
# (git cat-file keeps the annotated message; same lines release.yml reads)
TAG_MSG="$(git cat-file tag "${TAG}" 2>/dev/null || true)"
fetch_checked() {   # <url> <out> <tag line prefix>
  local want got
  want="$(sed -n "s/^$3: *\([0-9a-f]\{64\}\) *$/\1/p" <<< "$TAG_MSG" | head -n1)"
  [[ -n "$want" ]] || return 1
  curl -fsSL --retry 3 --retry-delay 5 -o "$2" "$1?t=$(date +%s)" || return 1
  got="$(shasum -a 256 "$2" | awk '{print $1}')"
  if [[ "$got" != "$want" ]]; then
    echo "warning: $1 is not the file tagged in ${TAG} -- its manifest entry is left as is" >&2
    return 1
  fi
}
EXTRA=()
if fetch_checked https://emule-qt.org/pub/GeoLite2-Country.mmdb "$WORK/GeoLite2-Country.mmdb" GeoLite2-Country-SHA256; then
  EXTRA+=(--geoip "$WORK/GeoLite2-Country.mmdb")
fi
if fetch_checked https://emule-qt.org/pub/resolver.zip "$WORK/resolver.zip" Hoster-Resolver-SHA256; then
  EXTRA+=(--resolver "$WORK/resolver.zip")
fi

# specialdlp versions as bundled in the tag (its recorded submodule commit),
# not whatever the working tree has checked out now
DLP_ROOT="$WORK/tagtree"
DLP_COMMIT="$(git rev-parse "${TAG}:${DLP_DIR}")"
mkdir -p "$DLP_ROOT/$DLP_DIR/specialdlp/specialdlp" "$DLP_ROOT/$DLP_DIR/include"
for f in CMakeLists.txt specialdlp/specialdlp/antiLeech.h include/specialdlp.h; do
  git -C "$DLP_DIR" show "${DLP_COMMIT}:${f}" > "$DLP_ROOT/$DLP_DIR/${f}" \
    || { echo "error: specialdlp commit ${DLP_COMMIT:0:12} not available locally" >&2; exit 1; }
done

scripts/update-manifest.sh --manifest "$WORK/manifest.json" --version "$NEW" --slug "$SLUG" \
  --from-github --repo-root "$DLP_ROOT" ${EXTRA[@]+"${EXTRA[@]}"} \
  || { echo "error: manifest not updated" >&2; exit 1; }
cat "$WORK/manifest.json" > "$PUBLISH_LOCAL_JSON"

echo "Publishing to ${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}:${PUBLISH_REMOTE_PATH} ..."
if ! rsync -avz -e "$SSH_CMD" "$PUBLISH_LOCAL_JSON" "$REMOTE_JSON"; then
  echo "error: upload failed -- the local manifest IS updated; re-run --publish-only" >&2
  exit 1
fi
echo
echo "Published manifest: latest=${NEW}  ->  ${RELEASE_URL}"
