#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
OUT_DIR="${ROOT_DIR}/out/${BOARD}"
OUT_CPIO="${OUT_DIR}/initramfs.cpio.gz"

STAGE_CACHE="/home/xiaoheng/Documents/youdao/RK_MTP_DebugTool/.build_cache/initramfs_stage"
BUSYBOX_BIN="${BUSYBOX_BIN:-${STAGE_CACHE}/bin/busybox}"
ADBD_BIN="${ADBD_BIN:-${STAGE_CACHE}/usr/bin/adbd}"
LIB64_SRC="${LIB64_SRC:-${STAGE_CACHE}/lib64}"

if [ ! -x "${BUSYBOX_BIN}" ] || [ ! -x "${ADBD_BIN}" ]; then
    echo "ERROR: Required aarch64 busybox/adbd binaries not found in ${STAGE_CACHE}" >&2
    exit 1
fi

mkdir -p "${OUT_DIR}"
WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT

mkdir -p "${WORK}"/{bin,sbin,usr/bin,lib/modules,lib64,proc,sys,dev,run,tmp,etc,root,mnt/userdisk,newroot}

cp -f "${BUSYBOX_BIN}" "${WORK}/bin/busybox"
chmod 0755 "${WORK}/bin/busybox"
ln -sf busybox "${WORK}/bin/sh"
ln -sf busybox "${WORK}/bin/ash"

# Bundle OpenPenBoot graphical dual-boot selector & kexec loader
if [ ! -x "${ROOT_DIR}/bootmenu/openpenboot" ]; then
    make -C "${ROOT_DIR}/bootmenu"
fi
cp -f "${ROOT_DIR}/bootmenu/openpenboot" "${WORK}/usr/bin/openpenboot"
chmod 0755 "${WORK}/usr/bin/openpenboot"
ln -sf openpenboot "${WORK}/usr/bin/openpenos-kexec-stock"

# Bundle Sitronix CF1216 touchscreen module so touch tap works inside OpenPenBoot
TS_KO="$(find "${OUT_DIR}/modules" -name "sitronix_cf1216.ko" 2>/dev/null | head -n 1 || true)"
if [ -n "${TS_KO}" ] && [ -f "${TS_KO}" ]; then
    cp -f "${TS_KO}" "${WORK}/lib/modules/sitronix_cf1216.ko"
fi

# Include unauthenticated root adbd + minimal glibc runtime as initramfs rescue fallback
cp -f "${ADBD_BIN}" "${WORK}/usr/bin/adbd"
chmod 0755 "${WORK}/usr/bin/adbd"
for lib in ld-linux-aarch64.so.1 libc.so.6 libpthread.so.0 libcrypto.so.1.1 libatomic.so.1 libz.so.1 libcrypt.so.1 libdl.so.2; do
    cp -f "${LIB64_SRC}/${lib}" "${WORK}/lib64/${lib}"
done
ln -sf ../lib64/ld-linux-aarch64.so.1 "${WORK}/lib/ld-linux-aarch64.so.1"

cat > "${WORK}/etc/passwd" << 'EOF'
root:x:0:0:root:/root:/bin/sh
EOF
cat > "${WORK}/etc/group" << 'EOF'
root:x:0:
EOF

# Precomputed 32-byte libavb_ab AvbABData marking slot_b=(15,0,1) & slot_a=(14,0,1) (CRC32=0x8a39d0c1)
python3 -c "import sys; open(sys.argv[1],'wb').write(bytes.fromhex('00414230010000000e0001000f0001000100000000000000000000008a39d0c1'))" \
    "${WORK}/etc/ab_slot_b_good.bin"

cat > "${WORK}/init" << 'EOF'
#!/bin/sh
export PATH=/usr/bin:/sbin:/bin
export HOME=/root

/bin/busybox --install -s /bin

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /dev/pts /dev/usb-ffs/adb /sys/kernel/config /sys/fs/pstore /run /tmp
mount -t devpts devpts /dev/pts
mount -t configfs none /sys/kernel/config 2>/dev/null || true
mount -t pstore pstore /sys/fs/pstore 2>/dev/null || true
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp

log_msg() {
    echo "<6>[openpenos-init] $*" > /dev/kmsg 2>/dev/null || true
    echo "[openpenos-init] $*" > /dev/pmsg0 2>/dev/null || true
    echo "[openpenos-init] $*"
}

# Start hardware watchdog feeder immediately (25s hardware reset safety)
WDT_DEV=""
WDT_PID=""
for w in /dev/watchdog0 /dev/watchdog; do
    if [ -c "$w" ]; then
        WDT_DEV="$w"
        /bin/busybox watchdog -t 5 -T 25 "$w" 2>/dev/null &
        WDT_PID="$!"
        log_msg "Started watchdog feeder (pid=${WDT_PID}) on ${w}"
        break
    fi
done

start_fallback_adb() {
    log_msg "Entering initramfs fallback ADB rescue mode..."
    SERIAL="2BB0600001918269"
    G="/sys/kernel/config/usb_gadget/rockchip"
    mkdir -p "${G}" "${G}/strings/0x409" "${G}/configs/b.1/strings/0x409" "${G}/functions/ffs.adb"
    echo 0x2207 > "${G}/idVendor"
    echo 0x0011 > "${G}/idProduct"
    echo 0x0310 > "${G}/bcdDevice"
    echo 0x0200 > "${G}/bcdUSB"
    echo "OpenPenOS" > "${G}/strings/0x409/manufacturer"
    echo "X3S-Initramfs-Rescue" > "${G}/strings/0x409/product"
    echo "${SERIAL}" > "${G}/strings/0x409/serialnumber"
    echo "adb" > "${G}/configs/b.1/strings/0x409/configuration"
    ln -sf "${G}/functions/ffs.adb" "${G}/configs/b.1/ffs.adb"
    mount -t functionfs adb /dev/usb-ffs/adb
    LD_LIBRARY_PATH=/lib64 /usr/bin/adbd &
    for _ in $(seq 1 40); do
        [ -e /dev/usb-ffs/adb/ep1 ] && break
        sleep 0.1
    done
    UDC="$(ls /sys/class/udc 2>/dev/null | head -n 1)"
    if [ -n "${UDC}" ]; then
        echo "${UDC}" > "${G}/UDC"
        log_msg "Bound fallback ADB gadget to UDC=${UDC}"
    else
        log_msg "ERROR: No UDC found in /sys/class/udc!"
    fi
    sleep 20
    reboot -f
}

# Wait up to 8s for userdisk partition (mmcblk1p14 or mmcblk0p14)
USERDISK_DEV=""
for i in $(seq 1 80); do
    if [ -b /dev/mmcblk1p14 ]; then
        USERDISK_DEV="/dev/mmcblk1p14"
        break
    elif [ -b /dev/mmcblk0p14 ]; then
        USERDISK_DEV="/dev/mmcblk0p14"
        break
    fi
    sleep 0.1
done

if [ -z "${USERDISK_DEV}" ]; then
    log_msg "ERROR: userdisk p14 block device did not appear!"
    start_fallback_adb
fi

log_msg "Mounting ${USERDISK_DEV} on /mnt/userdisk..."
if ! mount -t ext4 -o rw,relatime "${USERDISK_DEV}" /mnt/userdisk; then
    log_msg "ERROR: Failed to mount ${USERDISK_DEV}"
    start_fallback_adb
fi

# Persist early 6.1 kernel dmesg + previous boot pstore logs onto userdisk immediately
dmesg > /mnt/userdisk/.openpenos_early_kmsg.log 2>&1 || true
if ls /sys/fs/pstore/* >/dev/null 2>&1; then
    mkdir -p /mnt/userdisk/.openpenos_prev_pstore
    rm -f /mnt/userdisk/.openpenos_prev_pstore/* 2>/dev/null || true
    cp -f /sys/fs/pstore/* /mnt/userdisk/.openpenos_prev_pstore/ 2>/dev/null || true
fi

# Mark slot_b successful_boot=1 in misc (/dev/mmcblk1p5 @ 2048) once booted from eMMC slot_b
if grep -q "slot_suffix=_b" /proc/cmdline && grep -q "^PARTNAME=misc$" /sys/class/block/mmcblk1p5/uevent 2>/dev/null; then
    if ! dd if=/dev/mmcblk1p5 bs=1 skip=2048 count=32 2>/dev/null | cmp -s - /etc/ab_slot_b_good.bin; then
        dd if=/etc/ab_slot_b_good.bin of=/dev/mmcblk1p5 bs=1 seek=2048 count=32 conv=notrunc 2>/dev/null || true
        log_msg "Marked slot_b successful_boot=1 in /dev/mmcblk1p5 (misc)"
    fi
fi
sync

if grep -q "openpenos.rescue=1" /proc/cmdline; then
    log_msg "openpenos.rescue=1 requested; staying in initramfs"
    start_fallback_adb
fi

# Load touchscreen driver for interactive touch support inside OpenPenBoot
if [ -f /lib/modules/sitronix_cf1216.ko ]; then
    insmod /lib/modules/sitronix_cf1216.ko 2>/dev/null || true
fi

# Launch OpenPenBoot dual-boot graphical selector unless explicitly skipped
if ! grep -q "openpenos.skip_menu=1" /proc/cmdline && [ -x /usr/bin/openpenboot ]; then
    set +e
    /usr/bin/openpenboot --timeout 5
    BOOT_CHOICE="$?"
    set -e
    if [ "${BOOT_CHOICE}" -eq 20 ]; then
        log_msg "User selected Stock Youdao OS; executing kexec handoff..."
        if [ -n "${WDT_PID}" ]; then
            kill "${WDT_PID}" 2>/dev/null || true
            wait "${WDT_PID}" 2>/dev/null || true
            [ -n "${WDT_DEV}" ] && printf 'V' > "${WDT_DEV}" 2>/dev/null || true
        fi
        /usr/bin/openpenboot --kexec-stock
        log_msg "ERROR: kexec to stock OS failed; falling back to rescue ADB!"
        start_fallback_adb
    fi
fi

# Self-heal root directory mode (0755) and Debian usrmerge /lib -> usr/lib if an archive extraction replaced them
if [ -d /mnt/userdisk/.openpenos_root ]; then
    chown 0:0 /mnt/userdisk/.openpenos_root 2>/dev/null || true
    chmod 0755 /mnt/userdisk/.openpenos_root 2>/dev/null || true
fi
if [ -d /mnt/userdisk/.openpenos_root/usr/lib ] && [ ! -L /mnt/userdisk/.openpenos_root/lib ] && [ -d /mnt/userdisk/.openpenos_root/lib ]; then
    log_msg "Healing broken usrmerge /lib directory -> usr/lib symlink..."
    cp -af /mnt/userdisk/.openpenos_root/lib/* /mnt/userdisk/.openpenos_root/usr/lib/ 2>/dev/null || true
    rm -rf /mnt/userdisk/.openpenos_root/lib
    ln -sf usr/lib /mnt/userdisk/.openpenos_root/lib
    sync
fi

if { [ ! -x /mnt/userdisk/.openpenos_root/usr/lib/systemd/systemd ] && [ ! -L /mnt/userdisk/.openpenos_root/sbin/init ]; } || \
   [ ! -e /mnt/userdisk/.openpenos_root/lib/ld-linux-aarch64.so.1 ]; then
    log_msg "ERROR: /mnt/userdisk/.openpenos_root systemd init or ld-linux missing!"
    start_fallback_adb
fi

log_msg "Switching root into /userdisk/.openpenos_root (/sbin/init)..."
mkdir -p /mnt/userdisk/.openpenos_root/mnt/userdisk
mount --bind /mnt/userdisk/.openpenos_root /newroot
mount --move /mnt/userdisk /newroot/mnt/userdisk

# Cleanly hand off watchdog before exec switch_root (Debian systemd re-arms /dev/watchdog0)
if [ -n "${WDT_PID}" ]; then
    kill "${WDT_PID}" 2>/dev/null || true
    wait "${WDT_PID}" 2>/dev/null || true
    [ -n "${WDT_DEV}" ] && printf 'V' > "${WDT_DEV}" 2>/dev/null || true
fi

umount /dev/pts 2>/dev/null || true
umount /sys/kernel/config 2>/dev/null || true
umount /sys/fs/pstore 2>/dev/null || true
umount /run 2>/dev/null || true
umount /tmp 2>/dev/null || true
mount --move /dev /newroot/dev
umount /proc 2>/dev/null || true
umount /sys 2>/dev/null || true

exec /bin/busybox switch_root /newroot /sbin/init
log_msg "FATAL: switch_root failed!"
exec /bin/sh
EOF
chmod 0755 "${WORK}/init"

(cd "${WORK}" && find . -print0 | cpio --null -o --format=newc 2>/dev/null | gzip -9 > "${OUT_CPIO}")
echo "[initramfs] Built ${OUT_CPIO}:"
ls -lh "${OUT_CPIO}"
