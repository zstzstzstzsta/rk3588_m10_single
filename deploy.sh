#!/usr/bin/env bash
# ==============================================================================
# RK3588 M10 AF - Build & incremental deployment over ADB or SSH
#
# Deployment steps:
#   1. Build (unless --skip-build / --only-config)
#   2. Connect to the board and detect md5sum
#   3. Sync executable, config and web assets by MD5 (skip unchanged files)
#   4. Upload to a staging file, verify MD5, then atomically rename
#   5. Restart the service (unless --no-restart)
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="${SCRIPT_DIR}"

EXECUTABLE_NAME="m10_single_server"
SERVICE_SCRIPT_NAME="S99rk3588_m10_single"
LOCAL_SERVICE_SCRIPT="${ROOT_DIR}/scripts/${SERVICE_SCRIPT_NAME}"
BUILD_DIR="${BUILD_DIR:-${ROOT_DIR}/build}"
BUILD_TYPE="${BUILD_TYPE:-Release}"
LOCAL_CONFIG="${ROOT_DIR}/config/af_config.ini"
LOCAL_WEB_DIR="${ROOT_DIR}/web"

REMOTE_DIR="${REMOTE_DIR:-/userdata/rk3588_m10_single}"
REMOTE_PID="${REMOTE_PID_FILE:-}"

# Buildroot SysVinit integration (PROD-01)
REMOTE_INIT_DIR="${REMOTE_INIT_DIR:-/etc/init.d}"
REMOTE_SERVICE_SCRIPT="${REMOTE_INIT_DIR}/${SERVICE_SCRIPT_NAME}"
REMOTE_SERVICE_BACKUP="${REMOTE_DIR}/.${SERVICE_SCRIPT_NAME}.bak"
REMOTE_INIT_PID="${REMOTE_INIT_PID_FILE:-/var/run/rk3588_m10_single.pid}"
INSTALL_SERVICE=true
SERVICE_ONLY=false

TARGET="${TARGET:-${DEVICE_IP:-}}"
TRANSPORT="auto"
SSH_USER="${SSH_USER:-root}"
SSH_PORT="${SSH_PORT:-22}"
ADB_PORT="${ADB_PORT:-5555}"

ONLY_BUILD=false
ONLY_CONFIG=false
DO_BUILD=true
NO_RESTART=false
FORCE_RESTART=false
DEPLOY_CONFIG=true
DEPLOY_WEB=true
DRY_RUN=false
FORCE=false
ALLOW_FOREIGN_ARCH=false
CLEAN=false
VERBOSE=false
JOBS=""

ADB_BIN=""
ADB_SERIAL=""
ADB_PREFIX=()
SSH_USER_RESOLVED=""
SSH_HOST=""
SSH_PORT_RESOLVED=""
SSH_DEST=""
SSH_CMD=()
SCP_CMD=()

REMOTE_EXE=""
REMOTE_CONFIG=""
REMOTE_WEB_DIR=""
REMOTE_LOG_DIR=""
REMOTE_LOG=""
REMOTE_CAPTURE_DIR=""
REMOTE_STAGING=""
REMOTE_MD5_CMD=""

CONFIG_CHANGED=false
WEB_CHANGED=false
EXE_CHANGED=false
SERVICE_INSTALLED=false
SERVICE_WAS_RUNNING=false
EXE_STAGED=""
STAGE_SEQ=0

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Builds the project and deploys it to the board over ADB or SSH.

Target selection:
  --target, -s <host|serial>  Board IP, ADB serial, or SSH host.
                              Bare IPv4 is tried as <ip>:${ADB_PORT} for ADB.
  --transport <auto|adb|ssh>  Transport (default: auto; ADB first, then SSH)
  --user <name>               SSH user (default: root)
  --ssh-port <port>           SSH port (default: 22)
  --adb-port <port>           ADB-over-network port (default: 5555)

Build options:
  --build-dir <dir>           Build directory (default: <repo>/build)
  --build-type <type>         CMake build type (default: Release)
  --debug / --release         Shortcut for --build-type Debug/Release
  --skip-build                Use an existing executable instead of building
  --only-build                Build and exit without deploying
  --clean                     Remove the build directory before configuring
  -j, --jobs <n>              Parallel build jobs
  -v, --verbose               Verbose build commands

Deployment options:
  --only-config               Sync config and web only; do not replace the binary
  --no-config                 Do not deploy config/af_config.ini
  --no-web                    Do not deploy web/
  --no-restart                Do not stop/start the service (alias: --no-start)
  --restart                   Force a service restart even when files match
  --remote-dir <dir>          Remote project directory
                              (default: /userdata/rk3588_m10_single)
  --pid-file <path>           Remote PID file
                              (default: <remote-dir>/m10_single_server.pid)
  --force                     Upload even when MD5 matches
  --allow-foreign-arch        Skip the aarch64 binary check (testing only)
  --dry-run                   Print the plan without building or connecting

Service (SysVinit autostart, PROD-01):
  --install-service           Install ${SERVICE_SCRIPT_NAME} into ${REMOTE_INIT_DIR} (default)
  --no-install-service        Do not install the SysVinit autostart script
  --service-only              Only install/update the SysVinit autostart script

Other:
  -h, --help                  Show this help

Environment:
  TARGET, DEVICE_IP            Default target when --target is omitted
  BUILD_DIR, BUILD_TYPE        Defaults for --build-dir / --build-type
  REMOTE_DIR, REMOTE_PID_FILE  Remote project directory / PID file
  REMOTE_INIT_DIR              SysVinit directory on the board (default: /etc/init.d)
  REMOTE_INIT_PID_FILE         PID file used by the SysVinit script
                              (default: /var/run/rk3588_m10_single.pid)
  SSH_USER, SSH_PORT           SSH defaults
  ADB_PORT                     ADB-over-network default port
  SSH_OPTS                     Extra options passed to ssh/scp
  ADB_EXE                      Explicit adb executable

Examples:
  ./deploy.sh --target 192.168.1.100
  ./deploy.sh --transport adb --target 192.168.1.100
  ./deploy.sh --transport ssh --target 192.168.1.100 --user root
  ./deploy.sh --target 192.168.1.100 --skip-build
  ./deploy.sh --target 192.168.1.100 --only-config
  ./deploy.sh --only-build
  ./deploy.sh --target 192.168.1.100 --no-restart
  ./deploy.sh --target 192.168.1.100 --dry-run
  ./deploy.sh --target 192.168.1.100 --service-only
EOF
}

die() {
    echo "[ERROR] $*" >&2
    exit 1
}

warn() {
    echo "[WARN] $*" >&2
}

info() {
    echo "[DEPLOY] $*"
}

run_with_timeout() {
    local seconds="$1"
    shift
    if command -v timeout >/dev/null 2>&1; then
        timeout "${seconds}" "$@"
    else
        "$@"
    fi
}

validate_remote_path() {
    local path="$1"
    local name="$2"
    local normalized

    case "${path}" in
        /*) ;;
        *) die "${name} must be an absolute path: ${path}" ;;
    esac
    case "${path}" in
        *"'"*|*'"'*|*' '*|*$'\t'*|*$'\n'*|*:*)
            die "${name} contains unsupported characters: ${path}"
            ;;
    esac
    case "/${path}/" in
        *"/../"*) die "${name} must not contain '..': ${path}" ;;
    esac

    normalized="${path}"
    while [ "${normalized}" != "/" ] && [ "${normalized%/}" != "${normalized}" ]; do
        normalized="${normalized%/}"
    done
    if [ -z "${normalized}" ] || [ "${normalized}" = "/" ]; then
        die "${name} must not be /"
    fi
    printf '%s\n' "${normalized}"
}

normalize_build_dir() {
    case "${BUILD_DIR}" in
        /*) ;;
        *) BUILD_DIR="${ROOT_DIR}/${BUILD_DIR}" ;;
    esac
}

refresh_remote_paths() {
    REMOTE_DIR="$(validate_remote_path "${REMOTE_DIR}" "remote directory")"
    if [ -z "${REMOTE_PID}" ]; then
        REMOTE_PID="${REMOTE_DIR}/${EXECUTABLE_NAME}.pid"
    fi
    REMOTE_PID="$(validate_remote_path "${REMOTE_PID}" "PID file")"
    REMOTE_EXE="${REMOTE_DIR}/${EXECUTABLE_NAME}"
    REMOTE_CONFIG="${REMOTE_DIR}/af_config.ini"
    REMOTE_WEB_DIR="${REMOTE_DIR}/web"
    REMOTE_LOG_DIR="${REMOTE_DIR}/logs"
    REMOTE_LOG="${REMOTE_LOG_DIR}/${EXECUTABLE_NAME}.log"
    REMOTE_CAPTURE_DIR="${REMOTE_DIR}/af_captures"
    REMOTE_STAGING="${REMOTE_DIR}/.deploy.$$"
    LOCAL_EXE="${BUILD_DIR}/${EXECUTABLE_NAME}"
}

resolve_local_executable_path() {
    LOCAL_EXE="${BUILD_DIR}/${EXECUTABLE_NAME}"
}

resolve_adb_bin() {
    local candidate
    local -a candidates=()

    if [ -n "${ADB_EXE:-}" ]; then
        candidates+=("${ADB_EXE}")
    fi
    candidate="$(command -v adb 2>/dev/null || true)"
    if [ -n "${candidate}" ]; then
        candidates+=("${candidate}")
    fi
    candidates+=(
        "${HOME:-}/Android/Sdk/platform-tools/adb"
        "${HOME:-}/Android/Sdk/platform-tools/adb.exe"
        "/mnt/e/Android_SDK/platform-tools/adb.exe"
    )

    for candidate in "${candidates[@]}"; do
        if [ -n "${candidate}" ] && [ -x "${candidate}" ]; then
            ADB_BIN="${candidate}"
            return 0
        fi
    done
    return 1
}

adb_list_devices() {
    run_with_timeout 10 "${ADB_BIN}" devices </dev/null 2>/dev/null \
        | tr -d '\r' \
        | awk 'NR > 1 && $2 == "device" { print $1 }'
}

adb_connect_address() {
    local address="$1"
    run_with_timeout 8 "${ADB_BIN}" connect "${address}" </dev/null >/dev/null 2>&1 || true
    adb_list_devices | grep -Fxq "${address}"
}

adb_pick_target() {
    local first

    if [ -n "${TARGET}" ]; then
        case "${TARGET}" in
            usb|first|auto)
                first="$(adb_list_devices | head -n 1)"
                [ -n "${first}" ] || return 1
                ADB_SERIAL="${first}"
                return 0
                ;;
        esac

        if adb_list_devices | grep -Fxq "${TARGET}"; then
            ADB_SERIAL="${TARGET}"
            return 0
        fi

        if [[ "${TARGET}" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
            local address="${TARGET}:${ADB_PORT}"
            if adb_list_devices | grep -Fxq "${address}"; then
                ADB_SERIAL="${address}"
                return 0
            fi
            if adb_connect_address "${address}"; then
                ADB_SERIAL="${address}"
                return 0
            fi
        else
            if adb_connect_address "${TARGET}"; then
                ADB_SERIAL="${TARGET}"
                return 0
            fi
        fi

        local state
        state="$(run_with_timeout 5 "${ADB_BIN}" -s "${TARGET}" get-state </dev/null 2>/dev/null | tr -d '\r' || true)"
        if [ "${state}" = "device" ]; then
            ADB_SERIAL="${TARGET}"
            return 0
        fi
        return 1
    fi

    local -a devices=()
    mapfile -t devices < <(adb_list_devices)
    if [ "${#devices[@]}" -eq 1 ]; then
        ADB_SERIAL="${devices[0]}"
        return 0
    fi
    if [ "${#devices[@]}" -gt 1 ]; then
        echo "[ERROR] Multiple ADB devices found; select one with --target:" >&2
        printf '  %s\n' "${devices[@]}" >&2
    fi
    return 1
}

setup_adb_transport() {
    resolve_adb_bin || return 1
    adb_pick_target || return 1

    ADB_PREFIX=("${ADB_BIN}" -s "${ADB_SERIAL}")

    local state
    state="$(run_with_timeout 5 "${ADB_PREFIX[@]}" get-state </dev/null 2>/dev/null | tr -d '\r' || true)"
    [ "${state}" = "device" ] || return 1

    local probe
    probe="$(run_with_timeout 10 "${ADB_PREFIX[@]}" shell "printf ok" </dev/null 2>/dev/null | tr -d '\r' || true)"
    [ "${probe}" = "ok" ] || return 1

    info "Transport: adb"
    info "ADB target: ${ADB_SERIAL}"
    return 0
}

setup_ssh_transport() {
    [ -n "${TARGET}" ] || return 1

    local destination="${TARGET}"
    local user="${SSH_USER}"
    local port="${SSH_PORT}"

    if [[ "${destination}" == *@* ]]; then
        user="${destination%%@*}"
        destination="${destination#*@}"
    fi
    if [[ "${destination}" == *:* ]]; then
        port="${destination##*:}"
        destination="${destination%%:*}"
    fi

    [ -n "${destination}" ] || return 1
    case "${port}" in
        *[!0-9]*|"") return 1 ;;
    esac
    if [ "${port}" -lt 1 ] || [ "${port}" -gt 65535 ]; then
        return 1
    fi

    SSH_USER_RESOLVED="${user}"
    SSH_HOST="${destination}"
    SSH_PORT_RESOLVED="${port}"
    SSH_DEST="${SSH_USER_RESOLVED}@${SSH_HOST}"

    SSH_CMD=(
        ssh
        "-o" "BatchMode=yes"
        "-o" "StrictHostKeyChecking=accept-new"
        "-o" "ConnectTimeout=8"
        "-o" "ServerAliveInterval=5"
        "-o" "ServerAliveCountMax=3"
        "-o" "LogLevel=ERROR"
        -p "${SSH_PORT_RESOLVED}"
    )
    SCP_CMD=(
        scp
        -q
        "-o" "BatchMode=yes"
        "-o" "StrictHostKeyChecking=accept-new"
        "-o" "ConnectTimeout=8"
        "-o" "LogLevel=ERROR"
        -P "${SSH_PORT_RESOLVED}"
    )

    if [ -n "${SSH_OPTS:-}" ]; then
        local -a extra_opts=()
        read -r -a extra_opts <<< "${SSH_OPTS}"
        SSH_CMD+=("${extra_opts[@]}")
        SCP_CMD+=("${extra_opts[@]}")
    fi

    local probe
    probe="$(run_with_timeout 12 "${SSH_CMD[@]}" "${SSH_DEST}" "printf ok" </dev/null 2>/dev/null | tr -d '\r' || true)"
    [ "${probe}" = "ok" ] || return 1

    info "Transport: ssh"
    info "SSH target: ${SSH_DEST}:${SSH_PORT_RESOLVED}"
    return 0
}

resolve_transport() {
    case "${TRANSPORT}" in
        adb)
            setup_adb_transport || die "Unable to reach the board over ADB (target: '${TARGET:-auto}')"
            ;;
        ssh)
            setup_ssh_transport || die "Unable to reach the board over SSH (target: '${TARGET:-<unset>}')"
            ;;
        auto)
            if setup_adb_transport; then
                TRANSPORT="adb"
                return 0
            fi
            if [ -n "${TARGET}" ] && setup_ssh_transport; then
                TRANSPORT="ssh"
                return 0
            fi
            die "No reachable board found over ADB or SSH. Use --target <ip> and check the connection."
            ;;
        *)
            die "Unsupported transport: ${TRANSPORT}"
            ;;
    esac
}

run_remote() {
    local command="$1"
    local output=""
    local rc=0

    case "${TRANSPORT}" in
        adb)
            output="$(run_with_timeout 30 "${ADB_PREFIX[@]}" shell "${command}" </dev/null 2>&1)" || rc=$?
            ;;
        ssh)
            output="$(run_with_timeout 30 "${SSH_CMD[@]}" "${SSH_DEST}" "${command}" </dev/null 2>&1)" || rc=$?
            ;;
        *)
            return 1
            ;;
    esac

    printf '%s' "${output}" | tr -d '\r'
    return "${rc}"
}

run_remote_script() {
    local script="$1"
    local output=""
    local rc=0

    case "${TRANSPORT}" in
        adb)
            output="$(run_with_timeout 60 "${ADB_PREFIX[@]}" shell sh -s < "${script}" 2>&1)" || rc=$?
            ;;
        ssh)
            output="$(run_with_timeout 60 "${SSH_CMD[@]}" "${SSH_DEST}" sh -s < "${script}" 2>&1)" || rc=$?
            ;;
        *)
            return 1
            ;;
    esac

    printf '%s' "${output}" | tr -d '\r'
    return "${rc}"
}

make_remote_script() {
    local path
    path="$(mktemp "${TMPDIR:-/tmp}/m10_af_remote.XXXXXX")" || return 1
    {
        echo '#!/bin/sh'
        printf "SERVICE_NAME='%s'\n" "${EXECUTABLE_NAME}"
        printf "REMOTE_DIR='%s'\n" "${REMOTE_DIR}"
        printf "BIN='%s'\n" "${REMOTE_EXE}"
        printf "CONFIG='%s'\n" "${REMOTE_CONFIG}"
        printf "LOG_DIR='%s'\n" "${REMOTE_LOG_DIR}"
        printf "LOG_FILE='%s'\n" "${REMOTE_LOG}"
        printf "PID_FILE='%s'\n" "${REMOTE_PID}"
        printf "CAPTURE_DIR='%s'\n" "${REMOTE_CAPTURE_DIR}"
        printf "INIT_SCRIPT='%s'\n" "${REMOTE_SERVICE_SCRIPT}"
        printf "INIT_PID_FILE='%s'\n" "${REMOTE_INIT_PID}"
        printf "WATCHDOG_PID_FILE='/var/run/rk3588_m10_single_wd.pid'\n"
        cat <<'HELPERS'
pid_matches() {
    p="$1"
    [ -n "$p" ] || return 1
    [ -r "/proc/$p/comm" ] || return 1
    name=$(cat "/proc/$p/comm" 2>/dev/null)
    [ "$name" = "$SERVICE_NAME" ]
}
list_pids() {
    for d in /proc/[0-9]*; do
        p=${d#/proc/}
        [ -r "$d/comm" ] || continue
        name=$(cat "$d/comm" 2>/dev/null)
        if [ "$name" = "$SERVICE_NAME" ]; then
            printf '%s\n' "$p"
        fi
    done
}
HELPERS
        cat
    } > "${path}"
    printf '%s\n' "${path}"
}

remote_status() {
    local script output
    script="$(make_remote_script <<'EOF'
PID=""
if [ -f "$PID_FILE" ]; then
    PID=$(cat "$PID_FILE" 2>/dev/null)
fi
if pid_matches "$PID"; then
    echo "M10_STATUS_RUNNING pid=$PID"
    exit 0
fi
if command -v pidof >/dev/null 2>&1; then
    for p in $(pidof "$SERVICE_NAME" 2>/dev/null); do
        if [ -n "$p" ] && [ -d "/proc/$p" ]; then
            echo "M10_STATUS_RUNNING pid=$p"
            exit 0
        fi
    done
fi
for p in $(list_pids); do
    echo "M10_STATUS_RUNNING pid=$p"
    exit 0
done
echo "M10_STATUS_STOPPED"
exit 0
EOF
)"
    output="$(run_remote_script "${script}" || true)"
    rm -f "${script}"
    printf '%s\n' "${output}"
}

remote_stop() {
    local script output
    script="$(make_remote_script <<'EOF'
stop_pid() {
    p="$1"
    [ -n "$p" ] || return 0
    pid_matches "$p" || return 0
    kill "$p" 2>/dev/null || true
    i=0
    while pid_matches "$p" && [ "$i" -lt 5 ]; do
        sleep 1
        i=$((i + 1))
    done
    if pid_matches "$p"; then
        kill -9 "$p" 2>/dev/null || true
        sleep 1
    fi
}
# Stop watchdog and SysVinit service first so it cannot respawn during deployment
if [ -x "$INIT_SCRIPT" ]; then
    DAEMON="$BIN" WORKDIR="$REMOTE_DIR" CONFIG="$CONFIG" PIDFILE="$INIT_PID_FILE" "$INIT_SCRIPT" stop >/dev/null 2>&1 || true
fi
if [ -f "$WATCHDOG_PID_FILE" ]; then
    WD_PID=$(cat "$WATCHDOG_PID_FILE" 2>/dev/null || true)
    rm -f "$WATCHDOG_PID_FILE" 2>/dev/null || true
    if [ -n "$WD_PID" ] && [ -d "/proc/$WD_PID" ]; then
        kill "$WD_PID" 2>/dev/null || true
        sleep 1
        [ -d "/proc/$WD_PID" ] && kill -9 "$WD_PID" 2>/dev/null || true
    fi
fi
# Kill conflicting 3A server to guarantee M10 exclusive ISP ownership
killall -9 rkaiq_3A_server 2>/dev/null || true
pkill -9 -f rkaiq_3A_server 2>/dev/null || true
if [ -f "$PID_FILE" ]; then
    PID=$(cat "$PID_FILE" 2>/dev/null)
    if pid_matches "$PID"; then
        stop_pid "$PID"
    fi
fi
if command -v pidof >/dev/null 2>&1; then
    for p in $(pidof "$SERVICE_NAME" 2>/dev/null); do
        stop_pid "$p"
    done
fi
for p in $(list_pids); do
    case "$p" in
        ''|*[!0-9]*) continue ;;
    esac
    [ "$p" = "$$" ] && continue
    stop_pid "$p"
done
rm -f "$PID_FILE"
left=""
if command -v pidof >/dev/null 2>&1; then
    left=$(pidof "$SERVICE_NAME" 2>/dev/null | awk '{print $1}')
fi
if [ -z "$left" ]; then
    for p in $(list_pids); do
        left="$p"
        break
    done
fi
if [ -n "$left" ] && [ -d "/proc/$left" ]; then
    echo "M10_STOP_FAIL pid=$left"
    exit 1
fi
echo "M10_STOP_OK"
exit 0
EOF
)"
    output="$(run_remote_script "${script}" || true)"
    rm -f "${script}"
    printf '%s\n' "${output}"
}

remote_start() {
    local script output
    script="$(make_remote_script <<'EOF'
mkdir -p "$REMOTE_DIR" "$LOG_DIR" "$CAPTURE_DIR" "$(dirname "$PID_FILE")" || {
    echo "M10_START_FAIL mkdir"
    exit 1
}
# Kill conflicting 3A server to guarantee M10 exclusive ISP ownership
killall -9 rkaiq_3A_server 2>/dev/null || true
pkill -9 -f rkaiq_3A_server 2>/dev/null || true
rm -f /tmp/UNIX.domain0 2>/dev/null || true
if [ ! -x "$BIN" ]; then
    echo "M10_START_FAIL binary-not-executable"
    exit 1
fi
EXISTING=""
if command -v pidof >/dev/null 2>&1; then
    EXISTING=$(pidof "$SERVICE_NAME" 2>/dev/null | awk '{print $1}')
fi
if [ -z "$EXISTING" ] && [ -f "$PID_FILE" ]; then
    CANDIDATE=$(cat "$PID_FILE" 2>/dev/null)
    if pid_matches "$CANDIDATE"; then
        EXISTING="$CANDIDATE"
    fi
fi
if [ -z "$EXISTING" ]; then
    for p in $(list_pids); do
        EXISTING="$p"
        break
    done
fi
if [ -n "$EXISTING" ] && [ -d "/proc/$EXISTING" ]; then
    echo "$EXISTING" > "$PID_FILE"
    echo "M10_START_OK pid=$EXISTING already-running"
    exit 0
fi
rm -f "$PID_FILE"
if [ -x "$INIT_SCRIPT" ]; then
    if DAEMON="$BIN" WORKDIR="$REMOTE_DIR" CONFIG="$CONFIG" PIDFILE="$INIT_PID_FILE" "$INIT_SCRIPT" start; then
        if [ -f "$INIT_PID_FILE" ]; then
            cp -f "$INIT_PID_FILE" "$PID_FILE" 2>/dev/null || true
            PID=$(cat "$INIT_PID_FILE" 2>/dev/null || true)
            echo "M10_START_OK pid=$PID"
            exit 0
        fi
    fi
    echo "M10_START_FAIL init-script"
    tail -n 30 "${REMOTE_DIR}/logs/rk3588_m10_single.log" 2>/dev/null || true
    exit 1
fi
if [ -f "$LOG_FILE" ]; then
    SIZE=$(wc -c < "$LOG_FILE" 2>/dev/null || echo 0)
    if [ "$SIZE" -gt 5242880 ]; then
        mv -f "$LOG_FILE" "$LOG_FILE.old"
    fi
fi
cd "$REMOTE_DIR" || {
    echo "M10_START_FAIL chdir"
    exit 1
}
if command -v nohup >/dev/null 2>&1; then
    nohup "$BIN" --config "$CONFIG" >> "$LOG_FILE" 2>&1 < /dev/null &
else
    "$BIN" --config "$CONFIG" >> "$LOG_FILE" 2>&1 < /dev/null &
fi
PID=$!
echo "$PID" > "$PID_FILE"
sleep 2
if [ -d "/proc/$PID" ]; then
    echo "M10_START_OK pid=$PID"
    exit 0
fi
echo "M10_START_FAIL pid=$PID"
tail -n 30 "$LOG_FILE" 2>/dev/null
exit 1
EOF
)"
    output="$(run_remote_script "${script}" || true)"
    rm -f "${script}"
    printf '%s\n' "${output}"
}

remote_file_exists() {
    local path="$1"
    run_remote "test -f '${path}'" >/dev/null 2>&1
}

detect_remote_md5() {
    if run_remote "command -v md5sum >/dev/null 2>&1" >/dev/null 2>&1; then
        REMOTE_MD5_CMD="md5sum"
    elif run_remote "busybox md5sum /dev/null >/dev/null 2>&1" >/dev/null 2>&1; then
        REMOTE_MD5_CMD="busybox md5sum"
    else
        REMOTE_MD5_CMD=""
        warn "Remote md5sum not found; every file will be uploaded"
    fi
    if [ -n "${REMOTE_MD5_CMD}" ]; then
        info "Remote checksum: ${REMOTE_MD5_CMD}"
    fi
}

detect_remote_arch() {
    local arch
    arch="$(run_remote "uname -m" 2>/dev/null || true)"
    if [ -n "${arch}" ]; then
        info "Remote architecture: ${arch}"
        if [ "${arch}" != "aarch64" ]; then
            warn "Remote architecture is '${arch}', expected aarch64"
        fi
    fi
}

ensure_remote_dirs() {
    run_remote "mkdir -p '${REMOTE_DIR}' '${REMOTE_LOG_DIR}' '${REMOTE_CAPTURE_DIR}' '${REMOTE_WEB_DIR}' '${REMOTE_STAGING}'" >/dev/null \
        || die "Failed to create remote directories under ${REMOTE_DIR}"
    if [ "${INSTALL_SERVICE}" = true ]; then
        run_remote "mkdir -p '${REMOTE_INIT_DIR}'" >/dev/null 2>&1 \
            || die "Failed to create ${REMOTE_INIT_DIR} on the board"
    fi
}

# PROD-01: install the Buildroot SysVinit autostart script into /etc/init.d.
# The script is uploaded through the same MD5 + staging + atomic-rename path as
# the other artifacts, so a partially written file can never be left behind.
deploy_service_script() {
    [ -f "${LOCAL_SERVICE_SCRIPT}" ] || die "Service script not found: ${LOCAL_SERVICE_SCRIPT}"

    # Isolate and disable any conflicting dual-camera SysVinit scripts (S*rk3588_m10_af* / S*m10_af*)
    # so rcS never starts the dual-camera daemon before single-cam.
    local disable_script output
    disable_script="$(make_remote_script <<EOF
INIT_DIR='${REMOTE_INIT_DIR}'
for pat in "\${INIT_DIR}"/S*rk3588_m10_af* "\${INIT_DIR}"/S*m10_af*; do
    [ -e "\$pat" ] || continue
    base=\$(basename "\$pat")
    echo "[ISOLATE] Disabling conflicting dual-cam init script: \$pat"
    if [ -x "\$pat" ]; then
        "\$pat" stop >/dev/null 2>&1 || true
    fi
    rm -f "/etc/rc.d/\${base}" 2>/dev/null || true
    chmod a-x "\$pat" 2>/dev/null || true
    mv -f "\$pat" "\${INIT_DIR}/disabled_\${base}" 2>/dev/null || true
done
for pat in /etc/rc.d/S*rk3588_m10_af* /etc/rc.d/S*m10_af*; do
    [ -e "\$pat" ] || continue
    rm -f "\$pat" 2>/dev/null || true
done
for d in /proc/[0-9]*; do
    p=\${d#/proc/}
    [ "\$p" = "\$\$" ] && continue
    [ -r "\$d/comm" ] || continue
    comm=\$(cat "\$d/comm" 2>/dev/null)
    cmd=\$(tr '\0' ' ' < "\$d/cmdline" 2>/dev/null || true)
    case "\${comm}:\${cmd}" in
        *rk3588_m10_af*|*m10_af_server*)
            echo "[ISOLATE] Stopping residual dual-cam process pid=\$p"
            kill -TERM "\$p" 2>/dev/null || true
            i=0
            while [ -d "/proc/\$p" ] && [ "\$i" -lt 3 ]; do
                sleep 1
                i=\$((i + 1))
            done
            [ -d "/proc/\$p" ] && kill -KILL "\$p" 2>/dev/null || true
            ;;
    esac
done
EOF
)"
    output="$(run_remote_script "${disable_script}" || true)"
    rm -f "${disable_script}"
    if [ -n "${output}" ]; then
        printf '%s\n' "${output}"
    fi

    # Clean up any legacy or rogue backup/typo files in /etc/init.d matching ${SERVICE_SCRIPT_NAME}*
    # (e.g. S99rk3588_m10_single.bak or ,,.) so SysVinit rcS never executes duplicate instances.
    run_remote "rm -f '${REMOTE_INIT_DIR}/${SERVICE_SCRIPT_NAME}'.* '${REMOTE_INIT_DIR}/,,.' 2>/dev/null || true" >/dev/null 2>&1 || true

    if deploy_one_file "${LOCAL_SERVICE_SCRIPT}" "${REMOTE_SERVICE_SCRIPT}" 755 \
            "init.d/${SERVICE_SCRIPT_NAME}" "${REMOTE_SERVICE_BACKUP}"; then
        SERVICE_INSTALLED=true
        echo "[INFO] SysVinit autostart script installed (${REMOTE_SERVICE_SCRIPT})"
    fi

    # Some Buildroot images also scan /etc/rc.d; keep the symlink in sync.
    run_remote "if [ -d /etc/rc.d ]; then ln -sf '${REMOTE_SERVICE_SCRIPT}' '/etc/rc.d/${SERVICE_SCRIPT_NAME}'; fi" \
        >/dev/null 2>&1 || true
}

local_md5() {
    md5sum "$1" | awk '{print $1}'
}

remote_md5() {
    [ -n "${REMOTE_MD5_CMD}" ] || return 1
    local output
    output="$(run_remote "${REMOTE_MD5_CMD} '$1' 2>/dev/null | awk '{print \$1}'" 2>/dev/null || true)"
    printf '%s' "${output}" | tr -d '[:space:]'
}

file_changed() {
    local local_file="$1"
    local remote_file="$2"

    if [ "${FORCE}" = true ]; then
        return 0
    fi
    if [ -z "${REMOTE_MD5_CMD}" ]; then
        return 0
    fi

    local local_hash remote_hash
    local_hash="$(local_md5 "${local_file}")"
    remote_hash="$(remote_md5 "${remote_file}" || true)"
    [ "${local_hash}" != "${remote_hash}" ]
}

push_file() {
    local local_file="$1"
    local remote_file="$2"
    local output=""
    local rc=0

    case "${TRANSPORT}" in
        adb)
            output="$(run_with_timeout 120 "${ADB_PREFIX[@]}" push "${local_file}" "${remote_file}" </dev/null 2>&1)" || rc=$?
            ;;
        ssh)
            output="$(run_with_timeout 120 "${SCP_CMD[@]}" "${local_file}" "${SSH_DEST}:${remote_file}" </dev/null 2>&1)" || rc=$?
            ;;
        *)
            return 1
            ;;
    esac

    if [ "${rc}" -ne 0 ]; then
        echo "[ERROR] Upload failed: ${local_file} -> ${remote_file}" >&2
        if [ -n "${output}" ]; then
            printf '%s\n' "${output}" >&2
        fi
        return "${rc}"
    fi
    return 0
}

stage_file() {
    local local_file="$1"
    local remote_file="$2"
    local base temp

    base="$(basename "${remote_file}" | tr -c 'A-Za-z0-9._-' '_')"
    STAGE_SEQ=$((STAGE_SEQ + 1))
    temp="${REMOTE_STAGING}/.${base}.new.$$.${STAGE_SEQ}"

    echo "[PUSH] $(basename "${local_file}") -> ${remote_file}" >&2
    if ! push_file "${local_file}" "${temp}"; then
        run_remote "rm -f '${temp}'" >/dev/null 2>&1 || true
        return 1
    fi

    if [ -n "${REMOTE_MD5_CMD}" ]; then
        local local_hash remote_hash
        local_hash="$(local_md5 "${local_file}")"
        remote_hash="$(remote_md5 "${temp}" || true)"
        if [ -z "${remote_hash}" ] || [ "${local_hash}" != "${remote_hash}" ]; then
            echo "[ERROR] MD5 verification failed for ${remote_file}" >&2
            echo "        local=${local_hash} remote=${remote_hash:-<empty>}" >&2
            run_remote "rm -f '${temp}'" >/dev/null 2>&1 || true
            return 1
        fi
    fi

    printf '%s\n' "${temp}"
}

install_staged() {
    local temp="$1"
    local remote_file="$2"
    local mode="$3"
    local backup="${4:-}"
    local directory command output
    local rc=0

    directory="$(dirname "${remote_file}")"
    command="mkdir -p '${directory}' && chmod '${mode}' '${temp}'"
    if [ -n "${backup}" ]; then
        command="${command} && if [ -f '${remote_file}' ]; then cp -p '${remote_file}' '${backup}'; fi"
    fi
    command="${command} && mv -f '${temp}' '${remote_file}'"

    output="$(run_remote "${command}" 2>&1)" || rc=$?
    if [ "${rc}" -ne 0 ]; then
        echo "[ERROR] Failed to install ${remote_file}" >&2
        if [ -n "${output}" ]; then
            printf '%s\n' "${output}" >&2
        fi
        return "${rc}"
    fi
    return 0
}

deploy_one_file() {
    local local_file="$1"
    local remote_file="$2"
    local mode="$3"
    local label="$4"
    local backup="${5:-}"
    local temp

    if ! file_changed "${local_file}" "${remote_file}"; then
        echo "[SKIP] ${label} (MD5 match)"
        return 1
    fi

    temp="$(stage_file "${local_file}" "${remote_file}")" || die "Failed to upload ${label}"
    install_staged "${temp}" "${remote_file}" "${mode}" "${backup}" || die "Failed to install ${label}"
    echo "[OK]   ${label}"
    return 0
}

deploy_config() {
    [ -f "${LOCAL_CONFIG}" ] || die "Config not found: ${LOCAL_CONFIG}"
    if deploy_one_file "${LOCAL_CONFIG}" "${REMOTE_CONFIG}" 644 "af_config.ini" "${REMOTE_CONFIG}.bak"; then
        CONFIG_CHANGED=true
    fi
}

deploy_web() {
    [ -d "${LOCAL_WEB_DIR}" ] || die "Web directory not found: ${LOCAL_WEB_DIR}"

    local directory relative
    while IFS= read -r -d '' directory; do
        relative="${directory#${LOCAL_WEB_DIR}}"
        relative="${relative#/}"
        [ -n "${relative}" ] || continue
        run_remote "mkdir -p '${REMOTE_WEB_DIR}/${relative}'" >/dev/null \
            || die "Failed to create remote web directory: ${relative}"
    done < <(find "${LOCAL_WEB_DIR}" -type d -print0)

    local file remote_file
    while IFS= read -r -d '' file; do
        relative="${file#${LOCAL_WEB_DIR}/}"
        remote_file="${REMOTE_WEB_DIR}/${relative}"
        if deploy_one_file "${file}" "${remote_file}" 644 "web/${relative}"; then
            WEB_CHANGED=true
        fi
    done < <(find "${LOCAL_WEB_DIR}" -type f -print0 | sort -z)
}

deploy_executable() {
    if ! file_changed "${LOCAL_EXE}" "${REMOTE_EXE}"; then
        echo "[SKIP] executable (MD5 match)"
        EXE_CHANGED=false
        return 0
    fi

    EXE_CHANGED=true
    EXE_STAGED="$(stage_file "${LOCAL_EXE}" "${REMOTE_EXE}")" || die "Failed to upload executable"
    return 0
}

cleanup_remote_staging() {
    if [ -n "${REMOTE_STAGING}" ]; then
        run_remote "rm -rf '${REMOTE_STAGING}'" >/dev/null 2>&1 || true
    fi
}

check_local_executable() {
    [ -f "${LOCAL_EXE}" ] || die "Executable not found: ${LOCAL_EXE} (build first or drop --skip-build)"
    chmod +x "${LOCAL_EXE}" 2>/dev/null || true

    if command -v file >/dev/null 2>&1; then
        local description
        description="$(file -b "${LOCAL_EXE}" 2>/dev/null || true)"
        if [ -n "${description}" ]; then
            info "Binary: ${description}"
            if [[ "${description}" != *aarch64* ]] && [ "${ALLOW_FOREIGN_ARCH}" != true ]; then
                die "Refusing to deploy a non-aarch64 binary. Use --allow-foreign-arch only for testing."
            fi
        fi
    fi
}

run_build() {
    local -a args=()
    args+=(--build-dir "${BUILD_DIR}")
    args+=(--build-type "${BUILD_TYPE}")
    if [ -n "${JOBS}" ]; then
        args+=(--jobs "${JOBS}")
    fi
    if [ "${CLEAN}" = true ]; then
        args+=(--clean)
    fi
    if [ "${VERBOSE}" = true ]; then
        args+=(--verbose)
    fi

    info "Building ${BUILD_TYPE} into ${BUILD_DIR}"
    if [ -x "${ROOT_DIR}/scripts/build.sh" ]; then
        "${ROOT_DIR}/scripts/build.sh" "${args[@]}"
    else
        bash "${ROOT_DIR}/scripts/build.sh" "${args[@]}"
    fi
}

print_dry_run() {
    info "Dry run; no build or remote operation will be performed."
    if [ "${ONLY_BUILD}" = true ]; then
        echo "  build: ${ROOT_DIR}/scripts/build.sh --build-dir ${BUILD_DIR} --build-type ${BUILD_TYPE}"
        return 0
    fi
    if [ "${DO_BUILD}" = true ] && [ "${ONLY_CONFIG}" != true ]; then
        echo "  build: ${ROOT_DIR}/scripts/build.sh --build-dir ${BUILD_DIR} --build-type ${BUILD_TYPE}"
    else
        echo "  build: skipped"
    fi
    echo "  transport: ${TRANSPORT} (target: ${TARGET:-auto})"
    echo "  remote dir: ${REMOTE_DIR}"
    echo "  pid file: ${REMOTE_PID}"
    if [ "${ONLY_CONFIG}" != true ]; then
        echo "  executable: ${LOCAL_EXE} -> ${REMOTE_EXE}"
    fi
    if [ "${DEPLOY_CONFIG}" = true ]; then
        echo "  config: ${LOCAL_CONFIG} -> ${REMOTE_CONFIG}"
    fi
    if [ "${DEPLOY_WEB}" = true ]; then
        echo "  web: ${LOCAL_WEB_DIR}/ -> ${REMOTE_WEB_DIR}/"
    fi
    if [ "${NO_RESTART}" = true ]; then
        echo "  service: no restart"
    else
        echo "  service: restart when needed"
    fi
    if [ "${INSTALL_SERVICE}" = true ]; then
        echo "  init script: ${LOCAL_SERVICE_SCRIPT} -> ${REMOTE_SERVICE_SCRIPT} (chmod 755)"
    else
        echo "  init script: skipped"
    fi
    return 0
}

while [ $# -gt 0 ]; do
    case "$1" in
        --target|-s)
            [ $# -ge 2 ] || die "$1 requires an argument"
            TARGET="$2"
            shift 2
            ;;
        --transport)
            [ $# -ge 2 ] || die "$1 requires an argument"
            TRANSPORT="$2"
            shift 2
            ;;
        --user)
            [ $# -ge 2 ] || die "$1 requires an argument"
            SSH_USER="$2"
            shift 2
            ;;
        --ssh-port)
            [ $# -ge 2 ] || die "$1 requires an argument"
            SSH_PORT="$2"
            shift 2
            ;;
        --adb-port)
            [ $# -ge 2 ] || die "$1 requires an argument"
            ADB_PORT="$2"
            shift 2
            ;;
        --remote-dir)
            [ $# -ge 2 ] || die "$1 requires an argument"
            REMOTE_DIR="$2"
            shift 2
            ;;
        --pid-file)
            [ $# -ge 2 ] || die "$1 requires an argument"
            REMOTE_PID="$2"
            shift 2
            ;;
        --build-dir)
            [ $# -ge 2 ] || die "$1 requires an argument"
            BUILD_DIR="$2"
            shift 2
            ;;
        --build-type)
            [ $# -ge 2 ] || die "$1 requires an argument"
            BUILD_TYPE="$2"
            shift 2
            ;;
        --debug|debug|Debug)
            BUILD_TYPE="Debug"
            shift
            ;;
        --release|release|Release)
            BUILD_TYPE="Release"
            shift
            ;;
        --skip-build|--no-build)
            DO_BUILD=false
            shift
            ;;
        --only-build|only_build|Only_Build)
            ONLY_BUILD=true
            DO_BUILD=true
            shift
            ;;
        --only-config|only_config|Only_Config)
            ONLY_CONFIG=true
            DO_BUILD=false
            shift
            ;;
        --no-config)
            DEPLOY_CONFIG=false
            shift
            ;;
        --no-web)
            DEPLOY_WEB=false
            shift
            ;;
        --no-restart|--no-start|no_start|No_Start)
            NO_RESTART=true
            shift
            ;;
        --restart)
            NO_RESTART=false
            FORCE_RESTART=true
            shift
            ;;
        --force)
            FORCE=true
            shift
            ;;
        --install-service)
            INSTALL_SERVICE=true
            shift
            ;;
        --no-install-service)
            INSTALL_SERVICE=false
            shift
            ;;
        --service-only)
            SERVICE_ONLY=true
            DO_BUILD=false
            INSTALL_SERVICE=true
            shift
            ;;
        --allow-foreign-arch)
            ALLOW_FOREIGN_ARCH=true
            shift
            ;;
        --clean)
            CLEAN=true
            shift
            ;;
        --jobs|-j)
            [ $# -ge 2 ] || die "$1 requires an argument"
            JOBS="$2"
            shift 2
            ;;
        --verbose|-v)
            VERBOSE=true
            shift
            ;;
        --dry-run)
            DRY_RUN=true
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [ "${ONLY_BUILD}" = true ] && [ "${ONLY_CONFIG}" = true ]; then
    die "--only-build and --only-config cannot be used together"
fi
if [ "${ONLY_CONFIG}" = true ]; then
    DO_BUILD=false
fi
if [ "${DEPLOY_CONFIG}" != true ] && [ "${DEPLOY_WEB}" != true ] && [ "${ONLY_CONFIG}" = true ]; then
    die "--only-config requires config or web deployment (do not combine with --no-config and --no-web)"
fi
if [ -n "${JOBS}" ]; then
    case "${JOBS}" in
        *[!0-9]*|"") die "--jobs must be a positive integer" ;;
    esac
    [ "${JOBS}" -gt 0 ] || die "--jobs must be a positive integer"
fi
case "${ADB_PORT}" in
    *[!0-9]*|"") die "--adb-port must be a positive integer" ;;
esac
if [ "${ADB_PORT}" -lt 1 ] || [ "${ADB_PORT}" -gt 65535 ]; then
    die "--adb-port must be between 1 and 65535"
fi
case "${SSH_PORT}" in
    *[!0-9]*|"") die "--ssh-port must be a positive integer" ;;
esac
if [ "${SSH_PORT}" -lt 1 ] || [ "${SSH_PORT}" -gt 65535 ]; then
    die "--ssh-port must be between 1 and 65535"
fi

[ -n "${BUILD_DIR}" ] || die "Build directory must not be empty"
[ -n "${BUILD_TYPE}" ] || die "Build type must not be empty"
normalize_build_dir
refresh_remote_paths
resolve_local_executable_path

if [ "${DRY_RUN}" = true ]; then
    print_dry_run
    exit 0
fi

if [ "${ONLY_BUILD}" = true ]; then
    run_build
    [ -f "${LOCAL_EXE}" ] || die "Build completed but executable not found: ${LOCAL_EXE}"
    echo "[DONE] Build completed: ${LOCAL_EXE}"
    exit 0
fi

if [ "${DO_BUILD}" = true ]; then
    run_build
fi

if [ "${ONLY_CONFIG}" != true ]; then
    check_local_executable
fi

info "Connecting to board..."
resolve_transport
detect_remote_arch
detect_remote_md5
ensure_remote_dirs

STATUS_OUTPUT="$(remote_status)"
if [[ "${STATUS_OUTPUT}" == *M10_STATUS_RUNNING* ]]; then
    SERVICE_WAS_RUNNING=true
fi
if [ "${SERVICE_WAS_RUNNING}" = true ]; then
    info "Service is running before deployment"
elif [[ "${STATUS_OUTPUT}" == *M10_STATUS_STOPPED* ]]; then
    info "Service is not running before deployment"
else
    warn "Unable to determine service status before deployment"
fi

if [ "${DEPLOY_CONFIG}" = true ]; then
    deploy_config
else
    info "Skipping config deployment"
fi

if [ "${DEPLOY_WEB}" = true ]; then
    deploy_web
else
    info "Skipping web deployment"
fi

if [ "${ONLY_CONFIG}" != true ]; then
    deploy_executable
fi

# PROD-01: SysVinit autostart script
if [ "${INSTALL_SERVICE}" = true ]; then
    deploy_service_script
else
    info "Skipping SysVinit autostart script installation"
fi

if [ "${SERVICE_ONLY}" = true ]; then
    run_remote "sync" >/dev/null 2>&1 || true
    cleanup_remote_staging
    if [ "${SERVICE_INSTALLED}" = true ]; then
        echo "[DONE] SysVinit autostart script installed: ${REMOTE_SERVICE_SCRIPT}"
        echo "[INFO] Board reboot will autostart the service; verify with:"
        echo "       ${REMOTE_SERVICE_SCRIPT} status"
    else
        echo "[DONE] SysVinit autostart script already up to date: ${REMOTE_SERVICE_SCRIPT}"
    fi
    exit 0
fi

NEED_RESTART=false
if [ "${EXE_CHANGED}" = true ] || [ "${CONFIG_CHANGED}" = true ] || [ "${SERVICE_WAS_RUNNING}" != true ] || [ "${FORCE_RESTART}" = true ]; then
    NEED_RESTART=true
fi
if [ "${NO_RESTART}" = true ]; then
    NEED_RESTART=false
fi

if [ "${EXE_CHANGED}" = true ] && [ "${NEED_RESTART}" != true ]; then
    install_staged "${EXE_STAGED}" "${REMOTE_EXE}" 755 "${REMOTE_DIR}/.${EXECUTABLE_NAME}.bak" \
        || die "Failed to install executable"
    warn "Executable replaced, but --no-restart was set; the running process still uses the old binary"
fi
if [ "${CONFIG_CHANGED}" = true ] && [ "${NO_RESTART}" = true ]; then
    warn "Config replaced, but --no-restart was set; restart the service to apply it"
fi

if [ "${NEED_RESTART}" = true ]; then
    info "Stopping service before applying changes..."
    STOP_OUTPUT="$(remote_stop)"
    printf '%s\n' "${STOP_OUTPUT}"
    if [[ "${STOP_OUTPUT}" != *M10_STOP_OK* ]]; then
        if [ -n "${EXE_STAGED}" ]; then
            run_remote "rm -f '${EXE_STAGED}'" >/dev/null 2>&1 || true
        fi
        die "Failed to stop the service; restart aborted"
    fi

    if [ "${EXE_CHANGED}" = true ]; then
        if ! install_staged "${EXE_STAGED}" "${REMOTE_EXE}" 755 "${REMOTE_DIR}/.${EXECUTABLE_NAME}.bak"; then
            warn "Executable installation failed; attempting to start the previous binary"
            remote_start || true
            die "Executable installation failed"
        fi
    fi

    info "Starting service..."
    START_OUTPUT="$(remote_start)"
    printf '%s\n' "${START_OUTPUT}"

    if [[ "${START_OUTPUT}" != *M10_START_OK* ]]; then
        warn "Service failed to start; rolling back the last executable/config change"
        if [ "${EXE_CHANGED}" = true ] && remote_file_exists "${REMOTE_DIR}/.${EXECUTABLE_NAME}.bak"; then
            run_remote "mv -f '${REMOTE_DIR}/.${EXECUTABLE_NAME}.bak' '${REMOTE_EXE}'" >/dev/null 2>&1 || true
        fi
        if [ "${CONFIG_CHANGED}" = true ] && remote_file_exists "${REMOTE_CONFIG}.bak"; then
            run_remote "mv -f '${REMOTE_CONFIG}.bak' '${REMOTE_CONFIG}'" >/dev/null 2>&1 || true
        fi
        ROLLBACK_OUTPUT="$(remote_start)"
        printf '%s\n' "${ROLLBACK_OUTPUT}"
        die "Service failed to start. Check ${REMOTE_LOG}"
    fi

    # PROD-01: keep the SysVinit pid file in sync with the deploy-managed
    # process so `S99rk3588_m10_single status|stop` sees the running instance.
    if [ "${INSTALL_SERVICE}" = true ]; then
        run_remote "if [ -f '${REMOTE_PID}' ]; then mkdir -p \"\$(dirname '${REMOTE_INIT_PID}')\" 2>/dev/null; cp -f '${REMOTE_PID}' '${REMOTE_INIT_PID}' 2>/dev/null; fi" \
            >/dev/null 2>&1 || true
    fi
else
    if [ "${EXE_CHANGED}" != true ]; then
        info "No restart required"
    fi
fi

run_remote "sync" >/dev/null 2>&1 || true
cleanup_remote_staging

if [ "${TRANSPORT}" = "adb" ]; then
    run_with_timeout 10 "${ADB_BIN}" -s "${ADB_SERIAL}" forward --remove tcp:8088 >/dev/null 2>&1 || true
    if run_with_timeout 10 "${ADB_BIN}" -s "${ADB_SERIAL}" forward tcp:8088 tcp:8088 >/dev/null 2>&1; then
        info "ADB forward: tcp:8088 -> tcp:8088"
    else
        warn "Failed to set up ADB port forwarding for 8088"
    fi
fi

if [ "${WEB_CHANGED}" = true ]; then
    info "Web assets were updated"
fi

FINAL_STATUS="$(remote_status)"
if [[ "${FINAL_STATUS}" == *M10_STATUS_RUNNING* ]]; then
    info "Service status: running"
elif [[ "${FINAL_STATUS}" == *M10_STATUS_STOPPED* ]]; then
    info "Service status: stopped"
else
    warn "Service status: unknown"
fi

echo "[DONE] Deployment completed."
echo "       Remote directory: ${REMOTE_DIR}"
echo "       Log file:         ${REMOTE_LOG}"
if [ "${INSTALL_SERVICE}" = true ]; then
    echo "       Autostart script: ${REMOTE_SERVICE_SCRIPT}"
    echo "                         (${REMOTE_SERVICE_SCRIPT} start|stop|restart|status)"
fi
if [ "${TRANSPORT}" = "adb" ]; then
    echo "       Web console:      http://127.0.0.1:8088/ (via adb forward)"
else
    echo "       Web console:      http://${SSH_HOST}:8088/ (or use ssh -L 8088:127.0.0.1:8088 ${SSH_DEST})"
fi
