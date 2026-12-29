#!/usr/bin/env bash
set -euo pipefail

# Publishes the REST API description and its playground at https://emule-qt.org/pub/api/:
#   openapi.json   docs/openapi.json with the version of CMakeLists.txt and the default
#                  address of a core as server (in the repo it is "/", the web site there)
#   index.html     docs/rest-api-playground.html: Swagger UI with an editable core address
#   swagger-ui*    from data/config/webserver
# publish-release.sh runs it after the tag push. Linked from /features/rest-api-cli/.
#
# .env keys as for publish-release.sh: PUBLISH_SSH_USER/HOST (+ optional KEY, PASS), PUBLISH_REMOTE_PATH.
# Needs jq, curl, rsync; sshpass only for the password fallback.
#
# Usage: scripts/publish-openapi.sh [--out DIR]
#   --out DIR  write the files to DIR; upload nothing

OUT=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --out) [[ -n "${2:-}" ]] || { echo "error: --out needs a directory" >&2; exit 1; }
           OUT="$2"; shift 2 ;;
    *) echo "usage: $0 [--out DIR]" >&2; exit 1 ;;
  esac
done

die() { echo "error: $*" >&2; exit 1; }

[[ -z "$OUT" ]] || { mkdir -p "$OUT"; OUT="$(cd "$OUT" && pwd)"; }
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
command -v jq >/dev/null || die "jq not installed"

URL="https://emule-qt.org/pub/api"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"; if [[ "$(type -t publish_ssh_close)" == function ]]; then publish_ssh_close; fi' EXIT

# --- build --------------------------------------------------------------------
VERSION="$(grep -m1 '^ *VERSION [0-9]' CMakeLists.txt | grep -oE '[0-9]+\.[0-9]+\.[0-9]+')" \
  || die "could not read VERSION from CMakeLists.txt"
SITE="${OUT:-$WORK/api}"
mkdir -p "$SITE"
jq --arg v "$VERSION" '.info.version = $v | .servers = [{url: "http://localhost:4711"}]' \
  docs/openapi.json > "$SITE/openapi.json" || die "docs/openapi.json is not valid JSON"
sed "s/@VERSION@/${VERSION}/g" docs/rest-api-playground.html > "$SITE/index.html"
cp data/config/webserver/swagger-ui-bundle.js data/config/webserver/swagger-ui.css \
   data/config/webserver/swagger-ui.LICENSE.txt "$SITE/"
chmod 755 "$SITE"
chmod 644 "$SITE"/{openapi.json,index.html,swagger-ui-bundle.js,swagger-ui.css,swagger-ui.LICENSE.txt}
if [[ -n "$OUT" ]]; then
  echo "Built the API playground ${VERSION} in ${OUT}"
  exit 0
fi

# --- .env: only PUBLISH_* (same rules as publish-release.sh) --------------------
PUBLISH_SSH_USER="" PUBLISH_SSH_PASS="" PUBLISH_SSH_KEY="" PUBLISH_SSH_HOST="" PUBLISH_REMOTE_PATH=""
ENV_FILE="$ROOT/.env"
[[ -f "$ENV_FILE" ]] || die "${ENV_FILE} not found"
while IFS= read -r line || [[ -n "$line" ]]; do
  line="${line#"${line%%[![:space:]]*}"}"
  [[ -z "$line" || "$line" == \#* || "$line" != *=* ]] && continue
  key="${line%%=*}"; val="${line#*=}"
  key="${key//[[:space:]]/}"
  [[ "$key" == PUBLISH_* && "$key" =~ ^[A-Za-z_][A-Za-z0-9_]*$ ]] || continue
  val="${val#"${val%%[![:space:]]*}"}"; val="${val%"${val##*[![:space:]]}"}"
  if [[ ${#val} -ge 2 && ( "$val" == \"*\" || "$val" == \'*\' ) ]]; then val="${val:1:${#val}-2}"; fi
  printf -v "$key" '%s' "$val"
done < "$ENV_FILE"
for key in PUBLISH_SSH_USER PUBLISH_SSH_HOST PUBLISH_REMOTE_PATH; do
  [[ -n "${!key}" ]] || die "missing/empty in ${ENV_FILE}: ${key}"
done
# ssh key first, PUBLISH_SSH_PASS as the fallback: sets SSH_CMD
source "$ROOT/scripts/lib/publish-ssh.sh"
publish_ssh_setup || exit 1

# --- upload -------------------------------------------------------------------
echo "Uploading the API playground ${VERSION} ..."
rsync -rlpvz -e "$SSH_CMD" "$SITE/" \
  "${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}:${PUBLISH_REMOTE_PATH%/}/api/" || die "upload failed"
curl -fsSL --retry 3 -o "$WORK/check.json" "${URL}/openapi.json?t=$(date +%s)" \
  || die "uploaded file not reachable at ${URL}/openapi.json"
cmp -s "$WORK/check.json" "$SITE/openapi.json" || die "served openapi.json differs from the upload"
echo "Published ${URL}/ (openapi.json ${VERSION})"
