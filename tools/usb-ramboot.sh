#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
ITB_PATH="${ITB_PATH:-${ROOT_DIR}/out/${BOARD}/ramboot.itb}"
PROFILE_ROOT="${ROOT_DIR}/build/ramboot-profiles"
PROFILE_DIR="${PROFILE_ROOT}/${BOARD}"

RK_TOOL_DIR="${RK_TOOL_DIR:-/home/xiaoheng/Documents/youdao/RK_MTP_DebugTool}"
RK_RESCUE_BIN="${RK_RESCUE_BIN:-${RK_TOOL_DIR}/dist/linux-x86_64/rk-rescue}"
USB471_BIN="${USB471_BIN:-${RK_TOOL_DIR}/profiles/generic-rk3566/usb471.bin}"
USB472_BIN="${USB472_BIN:-${RK_TOOL_DIR}/profiles/generic-rk3566/usb472.bin}"

if [ ! -f "${ITB_PATH}" ]; then
    echo "ERROR: ${ITB_PATH} missing. Run 'make ramboot' first." >&2
    exit 1
fi
if [ ! -x "${RK_RESCUE_BIN}" ] || [ ! -f "${USB471_BIN}" ] || [ ! -f "${USB472_BIN}" ]; then
    echo "ERROR: USB RAM-boot loader tools not found under ${RK_TOOL_DIR}." >&2
    exit 1
fi

mkdir -p "${PROFILE_DIR}"
cp -f "${USB471_BIN}" "${PROFILE_DIR}/usb471.bin"
cp -f "${USB472_BIN}" "${PROFILE_DIR}/usb472.bin"
ln -sfn "${ITB_PATH}" "${PROFILE_DIR}/ramboot.itb"

cat > "${PROFILE_DIR}/profile.json" << EOF
{
  "id": "${BOARD}",
  "display_name": "OpenPenOS Dev RAM Boot (${BOARD})",
  "soc": "rk3566",
  "maskrom_pids": ["0x350a"],
  "chip_info_tokens": ["3566", "3568", "356X"],
  "board_compatibles": ["youdao,x3s", "rockchip,rk3566-cherry", "rockchip,rk3566"],
  "usb471": "usb471.bin",
  "usb472": "usb472.bin",
  "rescue_itb": "ramboot.itb",
  "usb_gadget": {
    "vid": "0x2207",
    "pid": "0x0011",
    "functions": ["adb"]
  }
}
EOF

echo "[usb-ramboot] Checking if device is in ADB OS to pre-enter Rockusb Loader cleanly..."
if timeout 3 adb devices 2>/dev/null | grep -qE '[[:space:]]device$'; then
    if timeout 2 adb shell 'uname -r' 2>/dev/null | tr -d '\r' | grep -q '^6\.1'; then
        timeout 2 adb shell 'sync' >/dev/null 2>&1 || true
        timeout 4 adb shell 'systemctl --reboot-argument=loader reboot' >/dev/null 2>&1 || true
    else
        timeout 5 adb reboot loader >/dev/null 2>&1 || true
    fi
    for _ in $(seq 1 12); do
        lsusb 2>/dev/null | grep -qi "2207:350a" && break
        sleep 0.5
    done
fi

echo "[usb-ramboot] Booting ${ITB_PATH} in pure RAM via Maskrom -> Fastboot..."
"${RK_RESCUE_BIN}" boot --profiles-dir "${PROFILE_ROOT}" --profile "${BOARD}" &
RESCUE_PID="$!"

# Return immediately once OpenPenOS 6.1 unauthenticated ADB is online (skipping 60s MTP wait)
for _ in $(seq 1 90); do
    if ! kill -0 "${RESCUE_PID}" 2>/dev/null; then
        break
    fi
    if timeout 2 adb shell 'uname -r' 2>/dev/null | tr -d '\r' | grep -q '^6\.1'; then
        kill "${RESCUE_PID}" 2>/dev/null || true
        break
    fi
    sleep 1
done
wait "${RESCUE_PID}" 2>/dev/null || true

echo "[usb-ramboot] Waiting for ADB enumeration..."
adb wait-for-device
KVER="$(adb shell 'uname -r' | tr -d '\r')"
OS_NAME="$(adb shell '. /etc/os-release 2>/dev/null && echo "$PRETTY_NAME"' | tr -d '\r')"
echo "[usb-ramboot] Connected! Kernel=${KVER}, OS=${OS_NAME}"
case "${KVER}" in
    6.1*)
        echo "[usb-ramboot] SUCCESS: OpenPenOS 6.1 + Debian is running in pure RAM!"
        exit 0
        ;;
    *)
        echo "[usb-ramboot] ERROR: Device is running ${KVER} instead of OpenPenOS 6.1." >&2
        exit 1
        ;;
esac
