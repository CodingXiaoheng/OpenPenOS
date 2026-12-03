#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
BOOT_B_IMG="${ROOT_DIR}/out/${BOARD}/boot_b.img"
MAX_BYTES=$((16 * 1024 * 1024))

usage() {
    cat <<EOF
Usage:
  ./tools/flash-boot-b.sh --flash          Write OpenPenOS dual-boot FIT to /dev/mmcblk1p7 (boot_b)
  ./tools/flash-boot-b.sh --restore-stock  Restore verified stock boot_b onto /dev/mmcblk1p7
EOF
}

MODE="${1:-}"
if [ "${MODE}" != "--flash" ] && [ "${MODE}" != "--restore-stock" ]; then
    usage
    exit 1
fi

KVER="$(adb shell 'uname -r' | tr -d '\r')"
case "${KVER}" in
    6.1*) ;;
    *)
        echo "ERROR: Connected device is running '${KVER}', expected OpenPenOS 6.1 (run ./tools/usb-ramboot.sh first)." >&2
        exit 1
        ;;
esac

# Verify partition label of mmcblk1p7 is strictly boot_b
PART_NAME="$(adb shell 'grep "^PARTNAME=" /sys/class/block/mmcblk1p7/uevent | cut -d= -f2' | tr -d '\r')"
if [ "${PART_NAME}" != "boot_b" ]; then
    echo "ERROR: /dev/mmcblk1p7 PARTNAME is '${PART_NAME}', expected 'boot_b'!" >&2
    exit 1
fi

if [ "${MODE}" = "--restore-stock" ]; then
    echo "[flash-boot-b] Restoring verified stock boot_b from /mnt/userdisk/.openpenos_stock/boot_stock.img..."
    adb shell '
        set -eu
        [ -f /mnt/userdisk/.openpenos_stock/boot_stock.img ]
        EXP_SHA="$(awk "{print \$1}" /mnt/userdisk/.openpenos_stock/boot_stock.img.sha256)"
        ACT_SHA="$(sha256sum /mnt/userdisk/.openpenos_stock/boot_stock.img | awk "{print \$1}")"
        [ "$EXP_SHA" = "$ACT_SHA" ]
        dd if=/mnt/userdisk/.openpenos_stock/boot_stock.img of=/dev/mmcblk1p7 bs=1M conv=fsync
        sync
        RB_SHA="$(sha256sum /dev/mmcblk1p7 | awk "{print \$1}")"
        [ "$EXP_SHA" = "$RB_SHA" ]
        echo "[flash-boot-b] Verified /dev/mmcblk1p7 SHA256=${RB_SHA} (stock restored!)"
    '
    exit 0
fi

if [ ! -f "${BOOT_B_IMG}" ]; then
    echo "ERROR: ${BOOT_B_IMG} not found. Run 'make boot_b' first." >&2
    exit 1
fi

IMG_BYTES="$(stat -c '%s' "${BOOT_B_IMG}")"
if [ "${IMG_BYTES}" -gt "${MAX_BYTES}" ]; then
    echo "ERROR: ${BOOT_B_IMG} (${IMG_BYTES} bytes) exceeds 16 MiB boot_b partition!" >&2
    exit 1
fi

LOCAL_SHA="$(sha256sum "${BOOT_B_IMG}" | awk '{print $1}')"
echo "[flash-boot-b] Image: ${BOOT_B_IMG} (${IMG_BYTES} bytes, SHA256=${LOCAL_SHA})"

echo "[flash-boot-b] Ensuring stock boot_b backup exists on /mnt/userdisk/.openpenos_stock/..."
adb shell '
    set -eu
    mkdir -p /mnt/userdisk/.openpenos_stock
    if [ ! -f /mnt/userdisk/.openpenos_stock/boot_stock.img ]; then
        dd if=/dev/mmcblk1p7 of=/mnt/userdisk/.openpenos_stock/boot_stock.img bs=1M conv=fsync
        sha256sum /mnt/userdisk/.openpenos_stock/boot_stock.img > /mnt/userdisk/.openpenos_stock/boot_stock.img.sha256
        sync
    fi
    ls -lh /mnt/userdisk/.openpenos_stock/boot_stock.img
'

echo "[flash-boot-b] Pushing boot_b.img and flashing /dev/mmcblk1p7..."
adb push "${BOOT_B_IMG}" /tmp/openpenos_boot_b.img
adb shell "
    set -eu
    PUSH_SHA=\"\$(sha256sum /tmp/openpenos_boot_b.img | awk '{print \$1}')\"
    [ \"\$PUSH_SHA\" = \"${LOCAL_SHA}\" ]
    dd if=/dev/zero of=/dev/mmcblk1p7 bs=1M count=16 conv=fsync 2>/dev/null || true
    dd if=/tmp/openpenos_boot_b.img of=/dev/mmcblk1p7 bs=64K conv=fsync
    rm -f /tmp/openpenos_boot_b.img
    sync
    RB_SHA=\"\$(head -c ${IMG_BYTES} /dev/mmcblk1p7 | sha256sum | awk '{print \$1}')\"
    [ \"\$RB_SHA\" = \"${LOCAL_SHA}\" ]
    echo \"[flash-boot-b] SUCCESS! Read-back verified SHA256=\${RB_SHA} on /dev/mmcblk1p7 (boot_b).\"
"
