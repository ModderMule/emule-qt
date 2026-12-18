#!/bin/sh
# emuleqt-entrypoint — first-run preferences.yml, PUID/PGID, then drop to `emule`
#
# Env vars are read on the first start only (no /config/preferences.yml yet).
# The daemon owns the file afterwards and rewrites it; later changes go through
# the web UI or the GUI. See docs/docker.md.
set -eu

CONFIG_DIR=/config
DATA_DIR=/data
PREFS="$CONFIG_DIR/preferences.yml"

log() { echo "[entrypoint] $*"; }

# 0/1, yes/no, true/false -> YAML bool
yml_bool() {
    case "$(echo "${1:-0}" | tr '[:upper:]' '[:lower:]')" in
        1|yes|true|on) echo true ;;
        *) echo false ;;
    esac
}

# Host networking: the container sees the host's own NICs (ethernet type, not a
# veth/macvlan peer whose iflink points elsewhere). In a bridge only eth0 = veth.
host_network() {
    for d in /sys/class/net/*; do
        [ "${d##*/}" = lo ] && continue
        [ "$(cat "$d/type" 2>/dev/null)" = 1 ] || continue
        [ "$(cat "$d/iflink" 2>/dev/null)" = "$(cat "$d/ifindex" 2>/dev/null)" ] && return 0
    done
    return 1
}

# -- PUID/PGID ---------------------------------------------------------------
if [ "$(id -u)" = "0" ]; then
    PUID="${PUID:-1000}"
    PGID="${PGID:-1000}"
    [ "$(id -g emule)" = "$PGID" ] || groupmod -o -g "$PGID" emule
    [ "$(id -u emule)" = "$PUID" ] || usermod -o -u "$PUID" emule
else
    # Started as non-root (docker --user, TrueNAS apps uid 568): no remap, no chown;
    # the volumes must already belong to this uid
    for d in "$CONFIG_DIR" "$DATA_DIR"; do
        if [ ! -w "$d" ]; then
            log "ERROR: $d is not writable by uid $(id -u):$(id -g) - chown the host path to it"
            exit 1
        fi
    done
    # uid without a passwd entry gets HOME=/; /home/emule belongs to 1000.
    # GUI caches + VNC password file go to the config volume instead
    if [ -z "${HOME:-}" ] || [ "$HOME" = "/" ] || [ ! -w "$HOME" ]; then
        export HOME="$CONFIG_DIR/home"
        mkdir -p "$HOME"
    fi
fi

mkdir -p "$CONFIG_DIR" "$DATA_DIR/incoming" "$DATA_DIR/temp"

# -- First run: write preferences.yml ----------------------------------------
if [ ! -f "$PREFS" ]; then
    IPC_TOKEN="${EMULEQT_IPC_TOKEN:-}"
    if [ -z "$IPC_TOKEN" ]; then
        IPC_TOKEN="$(head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n')"
        log "Generated IPC token (needed by a GUI outside the container): $IPC_TOKEN"
    fi

    ADMIN_HASH=""
    if [ -n "${EMULEQT_WEB_PASSWORD:-}" ]; then
        # Web server stores the lowercase SHA-256 hex of the password
        ADMIN_HASH="$(printf '%s' "$EMULEQT_WEB_PASSWORD" | sha256sum | cut -d' ' -f1)"
    elif [ "$(yml_bool "${EMULEQT_WEB:-1}")" = true ]; then
        log "WARNING: EMULEQT_WEB_PASSWORD not set - web UI login is denied until a password is set"
    fi

    # one port for eD2K TCP, eD2K/Kad UDP and ed3k (ed3k Protocol.md §14.1) unless set apart
    TCP_PORT="${EMULEQT_TCP_PORT:-4662}"
    UDP_PORT="${EMULEQT_UDP_PORT:-$TCP_PORT}"

    BT_PORT="${EMULEQT_BT_PORT:-6881}"
    WEB_PORT="${EMULEQT_WEB_PORT:-4711}"
    IPC_PORT="${EMULEQT_IPC_PORT:-4712}"

    # UPnP: auto = on with host networking only. In a bridge the router would map
    # the host's port to the container's private address, never reaching it; behind
    # Gluetun all traffic goes through the VPN.
    UPNP="${EMULEQT_UPNP:-auto}"
    if [ "$(echo "$UPNP" | tr '[:upper:]' '[:lower:]')" = auto ]; then
        UPNP=0
        if [ "$(yml_bool "${EMULEQT_GLUETUN:-0}")" = false ] && host_network; then
            UPNP=1
            log "Host networking detected: UPnP/NAT-PMP port mapping on"
        fi
    fi

    NICK_LINE=""
    [ -z "${EMULEQT_NICK:-}" ] || NICK_LINE="  nick: \"${EMULEQT_NICK}\""

    cat > "$PREFS" <<EOF
general:
  promptOnExit: false
${NICK_LINE}

network:
  port: ${TCP_PORT}
  udpPort: ${UDP_PORT}

ed3k:
  udpPort: ${TCP_PORT}

upnp:
  enableUPnP: $(yml_bool "$UPNP")

bittorrent:
  listenPort: ${BT_PORT}

directories:
  incomingDir: "${DATA_DIR}/incoming"
  tempDirs:
    - "${DATA_DIR}/temp"

ipc:
  enabled: true
  port: ${IPC_PORT}
  listenAddress: "${EMULEQT_IPC_LISTEN:-0.0.0.0}"
  tokens:
    - "${IPC_TOKEN}"

webserver:
  enabled: $(yml_bool "${EMULEQT_WEB:-1}")
  port: ${WEB_PORT}
  listenAddress: ""
  adminPassword: "${ADMIN_HASH}"
  restApiEnabled: $(yml_bool "${EMULEQT_REST:-0}")
  mcpEnabled: $(yml_bool "${EMULEQT_MCP:-0}")
  apiKey: "${EMULEQT_API_KEY:-}"

arr:
  apiEnabled: $(yml_bool "${EMULEQT_ARR:-0}")

gluetun:
  enabled: $(yml_bool "${EMULEQT_GLUETUN:-0}")
  url: "${EMULEQT_GLUETUN_URL:-http://127.0.0.1:8000}"
  apiKey: "${EMULEQT_GLUETUN_API_KEY:-}"
  portTarget: "${EMULEQT_GLUETUN_PORT_FOR:-ed2k}"
EOF
    log "Wrote first-run $PREFS"
fi

# -- Cloud/network mounts bound in -------------------------------------------
# A host rclone/NFS/SMB mount bound in without propagation is a snapshot: when the
# host remounts it (rclone restart), the container keeps an empty folder.
# mountinfo: id parent maj:min root mountpoint opts [optional...] - fstype source superopts
if [ -r /proc/self/mountinfo ]; then
    while IFS= read -r line; do
        pre="${line%% - *}"
        post="${line#* - }"
        fstype="${post%% *}"
        case "$fstype" in
            fuse.rclone|fuse.s3fs|fuse.gcsfuse|fuse.sshfs|fuse.goofys|fuse.blobfuse*|nfs|nfs4|cifs|smb3|davfs) ;;
            *) continue ;;
        esac
        case " $pre " in
            *" master:"*|*" shared:"*) continue ;;   # follows host remounts
        esac
        mnt="$(echo "$pre" | cut -d' ' -f5)"
        log "WARNING: $mnt ($fstype) is bound without mount propagation; a host remount leaves it empty here. Bind it with bind-propagation=rslave (docker -v host:$mnt:ro,rslave) - see docs/docker.md"
    done < /proc/self/mountinfo
fi

# -- Drop privileges ---------------------------------------------------------
if [ "$(id -u)" = "0" ]; then
    # Config is small: fix it all. Data may be huge: top-level dirs only.
    chown -R emule:emule "$CONFIG_DIR"
    chown emule:emule "$DATA_DIR" "$DATA_DIR/incoming" "$DATA_DIR/temp"
    # Home follows a PUID remap: GUI icons, fontconfig cache
    export HOME=/home/emule
    chown -R emule:emule "$HOME"
    exec setpriv --reuid=emule --regid=emule --init-groups /usr/local/bin/emuleqt-run "$@"
fi

exec /usr/local/bin/emuleqt-run "$@"
