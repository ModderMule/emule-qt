#!/bin/sh
# emuleqt-run — runs as `emule`: emulecored, plus the GUI stack with EMULEQT_GUI=1
#
# The daemon is the main process: when it exits the container stops. The GUI
# is restarted when closed; closing it never stops the core (daemonPath: local).
set -eu

CONFIG_DIR=/config
# GUI keeps its own prefs: ipc.listenAddress is the daemon's bind (0.0.0.0) but the
# GUI's connect target (loopback here); one shared file would fight over it
GUI_CONFIG_DIR="$CONFIG_DIR/gui"

log() { echo "[run] $*"; }

is_on() {
    case "$(echo "${1:-0}" | tr '[:upper:]' '[:lower:]')" in
        1|yes|true|on) return 0 ;;
        *) return 1 ;;
    esac
}

# value of "  key:" under top-level "section:" of a preferences.yml
yml_get() {
    awk -v s="$2:" -v k="$3:" '$0 == s {f = 1; next} /^[^ #]/ {f = 0} f && $1 == k {gsub(/"/, "", $2); print $2; exit}' "$1" 2>/dev/null
}

GUI_PIDS=""

start_gui() {
    # the core's IPC port (EMULEQT_IPC_PORT, or changed later in the GUI)
    IPC_PORT="$(yml_get "$CONFIG_DIR/preferences.yml" ipc port)"
    IPC_PORT="${IPC_PORT:-4712}"
    GUI_PORT="${EMULEQT_GUI_PORT:-5800}"
    VNC_PORT="${EMULEQT_VNC_PORT:-5900}"

    if [ ! -f "$GUI_CONFIG_DIR/preferences.yml" ]; then
        mkdir -p "$GUI_CONFIG_DIR"
        cat > "$GUI_CONFIG_DIR/preferences.yml" <<EOF
general:
  promptOnExit: false

ipc:
  enabled: true
  port: ${IPC_PORT}
  listenAddress: "127.0.0.1"
  daemonPath: "local"
EOF
    elif [ "$(yml_get "$GUI_CONFIG_DIR/preferences.yml" ipc port)" != "$IPC_PORT" ]; then
        awk -v p="$IPC_PORT" '/^[^ #]/ {f = ($0 == "ipc:")} f && $1 == "port:" {sub(/port:.*/, "port: " p)} {print}' \
            "$GUI_CONFIG_DIR/preferences.yml" > "$GUI_CONFIG_DIR/preferences.yml.tmp" \
            && mv "$GUI_CONFIG_DIR/preferences.yml.tmp" "$GUI_CONFIG_DIR/preferences.yml"
    fi

    # First free display: with host networking X's abstract socket lives in the
    # host's network namespace, so :0 may be taken there
    rm -f /tmp/.X*-lock /tmp/.X11-unix/X*
    DISPLAY_FILE="$(mktemp)"
    Xvfb -displayfd 3 -screen 0 "${EMULEQT_GUI_RES:-1600x1000x24}" -nolisten tcp 3>"$DISPLAY_FILE" &
    GUI_PIDS="$GUI_PIDS $!"
    i=0
    while [ ! -s "$DISPLAY_FILE" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
    DISPLAY_NUM="$(tr -dc 0-9 < "$DISPLAY_FILE")"
    rm -f "$DISPLAY_FILE"
    if [ -z "$DISPLAY_NUM" ]; then
        log "ERROR: Xvfb did not start"
        DISPLAY_NUM=0
    fi
    export DISPLAY=":$DISPLAY_NUM"
    i=0
    while [ ! -e "/tmp/.X11-unix/X$DISPLAY_NUM" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done

    openbox &
    GUI_PIDS="$GUI_PIDS $!"

    VNC_ARGS="-display $DISPLAY -forever -shared -quiet"
    if [ -n "${EMULEQT_VNC_PASSWORD:-}" ]; then
        x11vnc -storepasswd "$EMULEQT_VNC_PASSWORD" "${HOME:-/tmp}/.vncpass" >/dev/null
        VNC_ARGS="$VNC_ARGS -rfbauth ${HOME:-/tmp}/.vncpass"
    else
        VNC_ARGS="$VNC_ARGS -nopw"
        log "WARNING: EMULEQT_VNC_PASSWORD not set - the GUI on :$GUI_PORT is open to anyone who can reach it"
    fi
    # noVNC talks to x11vnc over a unix socket: no TCP port that could clash on
    # the host with host networking (TrueNAS VM displays use 5900+)
    VNC_SOCK=/tmp/.x11vnc.sock
    rm -f "$VNC_SOCK"
    if is_on "${EMULEQT_VNC_EXPOSE:-0}"; then
        VNC_ARGS="$VNC_ARGS -rfbport $VNC_PORT"
        VNC_UNIX=""
        VNC_TCP="localhost:$VNC_PORT"
    else
        VNC_ARGS="$VNC_ARGS -rfbport 0 -unixsock $VNC_SOCK"
        VNC_UNIX="--unix-target=$VNC_SOCK"
        VNC_TCP=""
    fi
    # shellcheck disable=SC2086
    x11vnc $VNC_ARGS &
    GUI_PIDS="$GUI_PIDS $!"

    # shellcheck disable=SC2086
    websockify --web /usr/share/novnc $VNC_UNIX "$GUI_PORT" $VNC_TCP >/dev/null 2>&1 &
    GUI_PIDS="$GUI_PIDS $!"

    # Restart the GUI whenever the user closes it. EMULEQT_DOCKER_GUI: a required
    # update must not quit it, the restart would run the same version again
    (
        while :; do
            EMULEQT_DOCKER_GUI=1 emuleqt --config "$GUI_CONFIG_DIR" || true
            sleep 2
        done
    ) &
    GUI_PIDS="$GUI_PIDS $!"

    log "GUI on http://<host>:$GUI_PORT"
}

stop_gui() {
    [ -n "$GUI_PIDS" ] || return 0
    # shellcheck disable=SC2086
    kill $GUI_PIDS 2>/dev/null || true
    pkill -u "$(id -u)" -x emuleqt.bin 2>/dev/null || true
}

is_on "${EMULEQT_GUI:-0}" && start_gui

emulecored --config "$CONFIG_DIR" "$@" &
DAEMON_PID=$!

# tini signals only us; pass the stop on to the daemon so it saves its part files
STOPPING=0
trap 'STOPPING=1; kill -TERM "$DAEMON_PID" 2>/dev/null || true' TERM INT HUP

status=0
# wait returns early on a trapped signal; keep waiting until the daemon is gone
while kill -0 "$DAEMON_PID" 2>/dev/null; do
    wait "$DAEMON_PID" || status=$?
done

# A trapped signal interrupts wait with 128+n; the daemon itself stopped cleanly
[ "$STOPPING" = 1 ] && [ "$status" -gt 128 ] && status=0

stop_gui
log "emulecored exited ($status)"
exit "$status"
