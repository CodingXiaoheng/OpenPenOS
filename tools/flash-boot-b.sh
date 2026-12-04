#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
BOOT_B_IMG="${ROOT_DIR}/out/${BOARD}/boot_b.img"
MAX_BYTES=$((16 * 1024 * 1024))

# 32-byte libavb_ab AvbABData packets at misc (/dev/mmcblk1p5) offset 2048 (verified against slot_normalize 0xa7a910):
# Note: libavb_ab requires !(tries_remaining && successful_boot) for every valid slot!
# slot_a=(prio=14, tries=0, succ=1), slot_b=(prio=15, tries=3/0, succ=0/1), last_boot=1 + IEEE CRC32 BE
AB_TRIAL_HEX="00414230010000000e0001000f030000010000000000000000000000064b5bce"
AB_GOOD_HEX="00414230010000000e0001000f0001000100000000000000000000008a39d0c1"

usage() {
    cat <<EOF
Usage:
  ./tools/flash-boot-b.sh --flash          Write OpenPenOS dual-boot FIT to /dev/mmcblk1p7 (boot_b) & activate slot_b
  ./tools/flash-boot-b.sh --restore-stock  Restore verified stock boot_b onto /dev/mmcblk1p7 & activate slot_b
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

# Verify partition labels of mmcblk1p7 (boot_b) and mmcblk1p5 (misc)
PART_BOOT="$(adb shell 'grep "^PARTNAME=" /sys/class/block/mmcblk1p7/uevent | cut -d= -f2' | tr -d '\r')"
PART_MISC="$(adb shell 'grep "^PARTNAME=" /sys/class/block/mmcblk1p5/uevent | cut -d= -f2' | tr -d '\r')"
if [ "${PART_BOOT}" != "boot_b" ] || [ "${PART_MISC}" != "misc" ]; then
    echo "ERROR: Unexpected partition labels p7='${PART_BOOT}' (want boot_b), p5='${PART_MISC}' (want misc)!" >&2
    exit 1
fi

write_ab_slot_b() {
    local hex="$1"
    local tmp_ab
    tmp_ab="$(mktemp)"
    python3 -c "import sys; open(sys.argv[1],'wb').write(bytes.fromhex(sys.argv[2]))" "${tmp_ab}" "${hex}"
    adb push "${tmp_ab}" /tmp/openpenos_ab.bin >/dev/null
    rm -f "${tmp_ab}"
    adb shell 'dd if=/dev/zero of=/dev/mmcblk1p5 bs=1K count=32 conv=notrunc 2>/dev/null && dd if=/tmp/openpenos_ab.bin of=/dev/mmcblk1p5 bs=1 seek=2048 count=32 conv=notrunc,fsync 2>/dev/null && rm -f /tmp/openpenos_ab.bin && sync'
}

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
    write_ab_slot_b "${AB_GOOD_HEX}"
    echo "[flash-boot-b] Activated slot_b (successful_boot=1) in /dev/mmcblk1p5 (misc)."
    exit 0
fi

if [ ! -f "${BOOT_B_IMG}" ]; then
    echo "ERROR: ${BOOT_B_IMG} not found. Run 'make boot_b' first." >&2
    exit 1
fi

if [ -x "${ROOT_DIR}/bootmenu/openpenboot" ]; then
    adb shell 'mkdir -p /usr/local/sbin'
    adb push "${ROOT_DIR}/bootmenu/openpenboot" /usr/local/sbin/openpenboot >/dev/null
    adb shell 'chmod 0755 /usr/local/sbin/openpenboot'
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

write_ab_slot_b "${AB_TRIAL_HEX}"
echo "[flash-boot-b] Activated slot_b (3-try A/B safety guard enabled; marked permanent automatically once OpenPenOS boots)."
