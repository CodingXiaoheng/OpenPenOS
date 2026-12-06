#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Non-destructive deployment & control helper for OpenFalcon on Youdao X7 Pro (YDPY02) stock OS.
# Stages all binaries under /userdisk/openfalcon (leaving read-only EROFS /, /userdata, Wi-Fi,
# and /var/run/miniapp-dbg.socket untouched) and provides reversible start / restore switching.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${X7P_BUILD_DIR:-${REPO_ROOT}/openfalcon/build/x7p-stock}"
PROFILE_JSON="${REPO_ROOT}/openfalcon/profiles/youdao-x7pro-stock.json"

X7P_SSH_HOST="${X7P_SSH_HOST:-root@192.168.55.1}"
X7P_SSH_PORT="${X7P_SSH_PORT:-22}"
X7P_PASS_FILE="${X7P_PASS_FILE:-}"
X7P_SSH_CTL="${X7P_SSH_CTL:-${HOME}/.ssh/master-${X7P_SSH_HOST}:${X7P_SSH_PORT}}"
ACTION="${1:-deploy}"

SSH_OPTS=(-o StrictHostKeyChecking=no -o ConnectTimeout=30 -p "${X7P_SSH_PORT}")

cleanup_askpass=""
cleanup() {
    if [[ -n "${cleanup_askpass}" && -f "${cleanup_askpass}" ]]; then
        rm -f "${cleanup_askpass}"
    fi
}
trap cleanup EXIT

run_ssh() {
    if [[ -S "${X7P_SSH_CTL}" ]] && ssh -S "${X7P_SSH_CTL}" -O check "${X7P_SSH_HOST}" >/dev/null 2>&1; then
        ssh -o ControlMaster=no -o ControlPath="${X7P_SSH_CTL}" "${SSH_OPTS[@]}" "${X7P_SSH_HOST}" "$@"
        return $?
    fi
    if [[ "${X7P_REUSE_ONLY:-0}" == "1" ]]; then
        echo "[!] Active SSH ControlMaster socket not found at ${X7P_SSH_CTL}" >&2
        return 255
    fi
    if [[ -n "${X7P_PASS_FILE}" && -f "${X7P_PASS_FILE}" ]]; then
        if [[ -z "${cleanup_askpass}" ]]; then
            cleanup_askpass="$(mktemp)"
            cat > "${cleanup_askpass}" <<EOF
#!/bin/sh
tr -d '\r\n' < "${X7P_PASS_FILE}"
EOF
            chmod 700 "${cleanup_askpass}"
        fi
        DISPLAY="${DISPLAY:-:0}" SSH_ASKPASS="${cleanup_askpass}" SSH_ASKPASS_REQUIRE=force \
            ssh "${SSH_OPTS[@]}" "${X7P_SSH_HOST}" "$@"
    else
        ssh "${SSH_OPTS[@]}" "${X7P_SSH_HOST}" "$@"
    fi
}

stage_and_upload() {
    for req in libfalcon.so libJQuickBase.so libjsapi_proxy.so libquickjs.so miniapp_cli vue.runtime.common.prod.js; do
        if [[ ! -f "${BUILD_DIR}/${req}" ]]; then
            echo "[!] Missing ${BUILD_DIR}/${req}. Run 'make -C openfalcon x7p-stock' first." >&2
            exit 1
        fi
    done

    local tmp_stage
    tmp_stage="$(mktemp -d)"
    mkdir -p "${tmp_stage}/lib" "${tmp_stage}/bin"
    cp -f "${BUILD_DIR}/libfalcon.so" "${tmp_stage}/lib/"
    cp -f "${BUILD_DIR}/libJQuickBase.so" "${tmp_stage}/lib/"
    cp -f "${BUILD_DIR}/libjsapi_proxy.so" "${tmp_stage}/lib/"
    cp -f "${BUILD_DIR}/libquickjs.so" "${tmp_stage}/lib/"
    cp -f "${BUILD_DIR}/vue.runtime.common.prod.js" "${tmp_stage}/vue.runtime.common.prod.js"
    cp -f "${BUILD_DIR}/vue.runtime.common.prod.js" "${tmp_stage}/lib/vue.runtime.common.prod.js"
    cp -f "${BUILD_DIR}/miniapp_cli" "${tmp_stage}/bin/"
    cp -f "${PROFILE_JSON}" "${tmp_stage}/device_profile.json"

    cat > "${tmp_stage}/bin/openfalcon-ctl" <<'EOF'
#!/bin/sh
set -e
OF_ROOT="/userdisk/openfalcon"
OF_SOCK="/tmp/openfalcon-dbg.socket"
OF_LOG="${OF_ROOT}/openfalcon.log"

stop_stock_dictpen() {
    for pid in $(ps -ef | awk '/guardian_run \/usr\/bin\/runDictPen/ && !/awk/ {print $1}'); do
        kill -9 "$pid" 2>/dev/null || true
    done
    for pid in $(ps -ef | awk '/\/usr\/bin\/runDictPen/ && !/guardian_run/ && !/awk/ {print $1}'); do
        kill -9 "$pid" 2>/dev/null || true
    done
    killall -9 miniapp 2>/dev/null || true
    rm -f "${OF_SOCK}"
}

case "${1:-status}" in
    start)
        stop_stock_dictpen
        sleep 0.3
        EXTRA_SOCK=""
        if ps -ef | grep -q '[p]m-guard'; then
            rm -f /var/run/miniapp-dbg.socket.real
            EXTRA_SOCK="/var/run/miniapp-dbg.socket.real"
        fi
        cd /oem/YoudaoDictPen/output
        LD_LIBRARY_PATH="${OF_ROOT}/lib:/oem/YoudaoDictPen/output/libs:/etc/miniapp/jsapis:/etc/miniapp/messageknife" \
        XDG_RUNTIME_DIR="/var/run" \
        OPENFALCON_PROFILE="${OF_ROOT}/device_profile.json" \
        OPENFALCON_SOCKET="${OF_SOCK}" \
        OPENFALCON_EXTRA_SOCKET="${EXTRA_SOCK}" \
            nohup /usr/bin/miniapp > "${OF_LOG}" 2>&1 < /dev/null &
        echo "OpenFalcon started (PID=$!, log=${OF_LOG}, socket=${OF_SOCK})"
        ;;
    stop)
        killall -9 miniapp 2>/dev/null || true
        rm -f "${OF_SOCK}" /var/run/miniapp-dbg.socket.real
        echo "OpenFalcon stopped."
        ;;
    restore)
        stop_stock_dictpen
        sleep 0.3
        nohup /usr/bin/guardian_run /usr/bin/runDictPen > /dev/null 2>&1 < /dev/null &
        echo "Restored stock Youdao miniapp supervisor (runDictPen)."
        ;;
    status)
        ps -ef | grep -E 'miniapp|runDictPen' | grep -v grep || true
        if [ -S "${OF_SOCK}" ]; then
            "${OF_ROOT}/bin/miniapp_cli" --socket "${OF_SOCK}" ps || true
            "${OF_ROOT}/bin/miniapp_cli" --socket "${OF_SOCK}" memoryUsage || true
        fi
        ;;
    cli)
        shift
        exec "${OF_ROOT}/bin/miniapp_cli" --socket "${OF_SOCK}" "$@"
        ;;
    *)
        echo "Usage: $0 {start|stop|restore|status|cli ...}" >&2
        exit 1
        ;;
esac
EOF
    chmod 0755 "${tmp_stage}/bin/openfalcon-ctl"

    echo "[*] Uploading OpenFalcon bundle to ${X7P_SSH_HOST}:${X7P_SSH_PORT}:/userdisk/openfalcon ..."
    tar -C "${tmp_stage}" -czf - . | run_ssh 'mkdir -p /userdisk/openfalcon && gzip -dc | tar -xf - -C /userdisk/openfalcon && chown -R root:root /userdisk/openfalcon'
    rm -rf "${tmp_stage}"
    echo "[+] Upload complete."
}

case "${ACTION}" in
    deploy)
        stage_and_upload
        run_ssh '/userdisk/openfalcon/bin/openfalcon-ctl start'
        ;;
    upload)
        stage_and_upload
        ;;
    start|stop|restore|status)
        run_ssh "/userdisk/openfalcon/bin/openfalcon-ctl ${ACTION}"
        ;;
    cli)
        shift
        run_ssh "/userdisk/openfalcon/bin/openfalcon-ctl cli $*"
        ;;
    *)
        echo "Usage: [X7P_SSH_HOST=root@host] [X7P_SSH_PORT=12223] [X7P_PASS_FILE=/path] $0 {deploy|upload|start|stop|restore|status|cli ...}" >&2
        exit 1
        ;;
esac
