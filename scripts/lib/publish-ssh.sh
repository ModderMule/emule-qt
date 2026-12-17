# shellcheck shell=bash
# Sourced by the publish scripts: ssh login to the web host, key first, password fallback,
# one login per run (the host blocks repeated logins): every ssh/rsync rides one master.
#
# In:  PUBLISH_SSH_USER, PUBLISH_SSH_HOST; optional PUBLISH_SSH_KEY (identity file, no spaces;
#      default: ssh's own keys and agent) and PUBLISH_SSH_PASS (fallback, needs sshpass).
# Out: SSH_CMD (for rsync -e, or unquoted as a command), SSH_MODE (key|password|shared).
#      Password mode exports SSHPASS, so callers never pass the password themselves.
#      Exported PUBLISH_SSH_CMD: publish scripts started from this one reuse the master.
# Call publish_ssh_close on exit (only the script that logged in closes the master).

_PUBLISH_SSH_OWNER=0
_PUBLISH_SSH_DIR=""

publish_ssh_setup() {
  local target="${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}"
  # started by a publish script that logged in already
  if [[ -n "${PUBLISH_SSH_CMD:-}" ]]; then
    SSH_CMD="$PUBLISH_SSH_CMD"
    SSH_MODE=shared
    return 0
  fi
  # socket in /tmp: the macOS $TMPDIR path is too long for a unix socket
  _PUBLISH_SSH_DIR="$(mktemp -d /tmp/pubssh.XXXXXX)" || return 1
  _PUBLISH_SSH_OWNER=1
  # auto: a master that timed out (ControlPersist) is made again by the next command
  local mux="-o ControlMaster=auto -o ControlPath=${_PUBLISH_SSH_DIR}/s -o ControlPersist=900"
  local base="ssh -o StrictHostKeyChecking=accept-new -o ConnectTimeout=20 $mux"
  local key_opts="-o BatchMode=yes"
  if [[ -n "${PUBLISH_SSH_KEY:-}" ]]; then
    local key="${PUBLISH_SSH_KEY/#\~/$HOME}"
    if [[ ! -r "$key" || "$key" == *[[:space:]]* ]]; then
      echo "error: PUBLISH_SSH_KEY not readable (or has spaces): $key" >&2
      return 1
    fi
    key_opts+=" -i $key -o IdentitiesOnly=yes"
  fi
  # the probe is the login: BatchMode never prompts, so a missing key fails fast
  if $base $key_opts "$target" true 2>/dev/null; then
    SSH_CMD="$base $key_opts"
    SSH_MODE=key
    unset SSHPASS
  else
    if [[ -z "${PUBLISH_SSH_PASS:-}" ]]; then
      echo "error: no ssh key login to ${target} and no PUBLISH_SSH_PASS in .env" >&2
      return 1
    fi
    if ! command -v sshpass >/dev/null 2>&1; then
      echo "error: no ssh key login to ${target}, and sshpass for the password is not installed" >&2
      echo "  brew install hudochenkov/sshpass/sshpass   (or add your key: ssh-copy-id ${target})" >&2
      return 1
    fi
    echo "note: no ssh key login to ${target}, using PUBLISH_SSH_PASS" >&2
    export SSHPASS="$PUBLISH_SSH_PASS"
    # keys off: an agent with many keys ends in "Too many authentication failures"
    SSH_CMD="sshpass -e $base -o PubkeyAuthentication=no -o PreferredAuthentications=password,keyboard-interactive"
    SSH_MODE=password
    if ! $SSH_CMD "$target" true; then
      echo "error: ssh password login to ${target} failed" >&2
      return 1
    fi
  fi
  export PUBLISH_SSH_CMD="$SSH_CMD"
}

publish_ssh_close() {
  [[ "$_PUBLISH_SSH_OWNER" -eq 1 && -n "$_PUBLISH_SSH_DIR" ]] || return 0
  ssh -o ControlPath="${_PUBLISH_SSH_DIR}/s" -O exit "${PUBLISH_SSH_USER}@${PUBLISH_SSH_HOST}" >/dev/null 2>&1 || true   # gone already: the caller's trap goes on
  rm -rf "$_PUBLISH_SSH_DIR"
  _PUBLISH_SSH_OWNER=0
}
