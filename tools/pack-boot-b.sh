#!/usr/bin/env bash
set -euo pipefail

# Build flashable single-kernel LZ4 self-extracting zImage Glue FIT for 16 MiB boot_b.
# Eliminates 6.1->6.1 kexec completely while solving every stock uboot_b (0x00a00000) quirk:
#   1. compression = "none" in FIT (bypasses uboot_b 12 MiB gzip cap & ulz4fn trailing-literal hang).
#   2. Stock 4.19 rk3566-cherry*.dtb / rk-kernel.dtb in resource.img (without logo_kernel*.bmp)
#      so uboot_b's early 4.19 DM/PMIC/SARADC init runs natively with VOP2 untouched.
#   3. 880-byte ARM64 zglue stub at 0x00a80000 (bootm-no-reloc=y) decompresses the full-featured
#      OpenPenOS 6.1.172 Image + built-in XZ initramfs directly to 0x02400000 (exact 2 MiB boundary),
#      flushes caches, sets x0 = 0x00a81000 (embedded 6.1 DTB), and jumps straight to 0x02400000:
#        - Default / OpenPenOS card -> direct switch_root into Debian 12 (/mnt/userdisk/.openpenos_root)
#        - Stock Youdao OS card     -> verified 6.1->4.19 kexec into Stock Youdao OS
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
JOBS="${JOBS:-$(nproc)}"
OUT_DIR="${ROOT_DIR}/out/${BOARD}"
BL_DIR="${OUT_DIR}/bootloader"
KBUILD_DIR="${ROOT_DIR}/build/kernel-${BOARD}"
KERNEL_SRC="${ROOT_DIR}/sources/kernel"
HOST_TOOLS_DIR="${ROOT_DIR}/build/host-tools"
RESOURCE_TOOL="${HOST_TOOLS_DIR}/resource_tool"

STAGE_CACHE="/home/xiaoheng/Documents/youdao/RK_MTP_DebugTool/.build_cache/initramfs_stage"
BUSYBOX_BIN="${BUSYBOX_BIN:-${STAGE_CACHE}/bin/busybox}"
ZGLUE_BIN="${ROOT_DIR}/bootmenu/zglue.bin"

RAW_DTB="${OUT_DIR}/rk3566-${BOARD}.dtb"
EMBED_DTB="${BL_DIR}/stage1_embedded.dtb"
SELF_KERNEL="${BL_DIR}/Image"
SELF_LZ4="${BL_DIR}/Image.lz4"
WRAPPED_KERNEL="${BL_DIR}/Image.bootb"
RESOURCE_IMG="${BL_DIR}/resource.img"
STOCK_FDT="${BL_DIR}/stock_uboot_fdt.dtb"
FIT_ITS="${OUT_DIR}/boot_b.its"
FIT_IMG="${OUT_DIR}/boot_b.img"
MAX_BYTES=$((16 * 1024 * 1024))

mkdir -p "${BL_DIR}"

if [ ! -f "${OUT_DIR}/Image" ] || [ ! -f "${RAW_DTB}" ]; then
    "${ROOT_DIR}/scripts/build-kernel.sh"
fi
make -C "${ROOT_DIR}/bootmenu"
if [ ! -x "${RESOURCE_TOOL}" ]; then
    mkdir -p "${HOST_TOOLS_DIR}"
    gcc -O2 -Wno-discarded-qualifiers "${KERNEL_SRC}/scripts/resource_tool.c" -o "${RESOURCE_TOOL}"
fi

WORK="$(mktemp -d)"
cleanup() {
    if [ -f "${KBUILD_DIR}/.config" ]; then
        "${KERNEL_SRC}/scripts/config" --file "${KBUILD_DIR}/.config" --set-str CONFIG_INITRAMFS_SOURCE "" || true
    fi
    rm -rf "${WORK}"
}
trap cleanup EXIT

# 1. Assemble compact built-in XZ initramfs (static busybox + static openpenboot + sitronix_cf1216.ko)
INITRD_DIR="${WORK}/initrd"
mkdir -p "${INITRD_DIR}"/{bin,sbin,usr/bin,lib/modules,proc,sys,dev,dev/pts,run,tmp,etc,mnt/userdisk,newroot}

cp -f "${BUSYBOX_BIN}" "${INITRD_DIR}/bin/busybox"
chmod 0755 "${INITRD_DIR}/bin/busybox"
ln -sf busybox "${INITRD_DIR}/bin/sh"

cp -f "${ROOT_DIR}/bootmenu/openpenboot" "${INITRD_DIR}/usr/bin/openpenboot"
chmod 0755 "${INITRD_DIR}/usr/bin/openpenboot"

TS_KO="$(find "${OUT_DIR}/modules" -name 'sitronix_cf1216.ko' 2>/dev/null | head -n 1 || true)"
if [ -n "${TS_KO}" ] && [ -f "${TS_KO}" ]; then
    cp -f "${TS_KO}" "${INITRD_DIR}/lib/modules/sitronix_cf1216.ko"
fi

# Precomputed 32-byte libavb_ab AvbABData marking slot_b=(15,0,1) & slot_a=(14,0,1) (CRC32=0x8a39d0c1)
python3 -c "import sys; open(sys.argv[1],'wb').write(bytes.fromhex('00414230010000000e0001000f0001000100000000000000000000008a39d0c1'))" \
    "${INITRD_DIR}/etc/ab_slot_b_good.bin"

cat > "${INITRD_DIR}/init" << 'EOF'
#!/bin/sh
export PATH=/usr/bin:/sbin:/bin
export HOME=/root

/bin/busybox --install -s /bin

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /dev/pts /sys/kernel/config /sys/fs/pstore /run /tmp /mnt/userdisk /newroot
mount -t devpts devpts /dev/pts 2>/dev/null || true
mount -t configfs none /sys/kernel/config 2>/dev/null || true
mount -t pstore pstore /sys/fs/pstore 2>/dev/null || true
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp

log_msg() {
    echo "<6>[openpenos-init] $*" > /dev/kmsg 2>/dev/null || true
    echo "[openpenos-init] $*" > /dev/pmsg0 2>/dev/null || true
}

# Feed hardware watchdog immediately (25s hardware reset safety)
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

stop_wdt_for_switch_root() {
    if [ -n "${WDT_PID}" ]; then
        kill "${WDT_PID}" 2>/dev/null || true
        wait "${WDT_PID}" 2>/dev/null || true
        # Keep hardware WDT armed (25s) across switch_root; systemd PID 1 takes over within 1s
    fi
}

# Wait up to 8s for userdisk partition (mmcblk1p14 or mmcblk0p14)
USERDISK_DEV=""
for _ in $(seq 1 80); do
    if [ -b /dev/mmcblk1p14 ]; then
        USERDISK_DEV="/dev/mmcblk1p14"
        break
    elif [ -b /dev/mmcblk0p14 ]; then
        USERDISK_DEV="/dev/mmcblk0p14"
        break
    fi
    sleep 0.1
done

if [ -n "${USERDISK_DEV}" ]; then
    mount -t ext4 -o rw,relatime "${USERDISK_DEV}" /mnt/userdisk 2>/dev/null || true
    dmesg > /mnt/userdisk/.openpenos_early_kmsg.log 2>&1 || true
    if ls /sys/fs/pstore/* >/dev/null 2>&1; then
        mkdir -p /mnt/userdisk/.openpenos_prev_pstore
        rm -f /mnt/userdisk/.openpenos_prev_pstore/* 2>/dev/null || true
        cp -f /sys/fs/pstore/* /mnt/userdisk/.openpenos_prev_pstore/ 2>/dev/null || true
    fi
fi

# Permanently validate slot_b in misc (/dev/mmcblk1p5 @ 2048) once Linux 6.1 boots from slot_b
if grep -q "slot_suffix=_b" /proc/cmdline && grep -q "^PARTNAME=misc$" /sys/class/block/mmcblk1p5/uevent 2>/dev/null; then
    if ! dd if=/dev/mmcblk1p5 bs=1 skip=2048 count=32 2>/dev/null | cmp -s - /etc/ab_slot_b_good.bin; then
        dd if=/etc/ab_slot_b_good.bin of=/dev/mmcblk1p5 bs=1 seek=2048 count=32 conv=notrunc 2>/dev/null || true
        log_msg "Marked slot_b successful_boot=1 in /dev/mmcblk1p5 (misc)"
    fi
fi
sync

if [ -f /lib/modules/sitronix_cf1216.ko ]; then
    insmod /lib/modules/sitronix_cf1216.ko 2>/dev/null || true
fi

BOOT_CHOICE=0
if [ -f /mnt/userdisk/.openpenos_boot_stock_once ]; then
    rm -f /mnt/userdisk/.openpenos_boot_stock_once
    sync
    log_msg "One-shot .openpenos_boot_stock_once flag detected -> selecting Stock Youdao OS"
    BOOT_CHOICE=20
elif ! grep -q "openpenos.skip_menu=1" /proc/cmdline && [ -x /usr/bin/openpenboot ]; then
    /usr/bin/openpenboot --timeout 5 || BOOT_CHOICE="$?"
fi

if [ "${BOOT_CHOICE}" -eq 20 ]; then
    log_msg "Booting Stock Youdao OS via kexec..."
    if [ -n "${WDT_PID}" ]; then
        kill "${WDT_PID}" 2>/dev/null || true
        wait "${WDT_PID}" 2>/dev/null || true
    fi
    /usr/bin/openpenboot --kexec-stock
fi

# Self-heal Debian usrmerge /lib -> usr/lib if an archive extraction replaced the symlink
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

if { [ -x /mnt/userdisk/.openpenos_root/usr/lib/systemd/systemd ] || [ -L /mnt/userdisk/.openpenos_root/sbin/init ]; } && \
   [ -e /mnt/userdisk/.openpenos_root/lib/ld-linux-aarch64.so.1 ]; then
    log_msg "Switching root into /mnt/userdisk/.openpenos_root (/sbin/init)..."
    mkdir -p /mnt/userdisk/.openpenos_root/mnt/userdisk
    mount --bind /mnt/userdisk/.openpenos_root /newroot
    mount --move /mnt/userdisk /newroot/mnt/userdisk

    stop_wdt_for_switch_root

    umount /dev/pts 2>/dev/null || true
    umount /sys/kernel/config 2>/dev/null || true
    umount /sys/fs/pstore 2>/dev/null || true
    umount /run 2>/dev/null || true
    umount /tmp 2>/dev/null || true
    mount --move /dev /newroot/dev
    umount /proc 2>/dev/null || true
    umount /sys 2>/dev/null || true

    exec /bin/busybox switch_root /newroot /sbin/init
fi

# Safety fallback if .openpenos_root is absent on userdisk: boot Stock Youdao OS
log_msg "WARN: /mnt/userdisk/.openpenos_root missing; falling back to Stock Youdao OS..."
if [ -n "${WDT_PID}" ]; then
    kill "${WDT_PID}" 2>/dev/null || true
    wait "${WDT_PID}" 2>/dev/null || true
fi
/usr/bin/openpenboot --kexec-stock
reboot -f
EOF
chmod 0755 "${INITRD_DIR}/init"

BOOTB_CPIO="${WORK}/bootb_initramfs.cpio"
(cd "${INITRD_DIR}" && find . -print0 | cpio --null -o --owner=0:0 --format=newc 2>/dev/null > "${BOOTB_CPIO}")

# 2. Link full-featured OpenPenOS 6.1.172 Image with built-in XZ initramfs and compress with LZ4 Legacy
echo "[boot_b] Linking full OpenPenOS 6.1.172 Image with built-in XZ initramfs..."
"${KERNEL_SRC}/scripts/config" --file "${KBUILD_DIR}/.config" \
    --set-str CONFIG_INITRAMFS_SOURCE "${BOOTB_CPIO}" \
    --enable CONFIG_INITRAMFS_COMPRESSION_XZ
make -C "${KERNEL_SRC}" O="${KBUILD_DIR}" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig >/dev/null
rm -f "${KBUILD_DIR}/usr/initramfs_data.cpio"* "${KBUILD_DIR}/usr/initramfs_inc_data"
make -C "${KERNEL_SRC}" O="${KBUILD_DIR}" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"${JOBS}" Image >/dev/null

cp -f "${KBUILD_DIR}/arch/arm64/boot/Image" "${SELF_KERNEL}"
lz4 -l -9 -f "${SELF_KERNEL}" "${SELF_LZ4}" >/dev/null

# Restore clean CONFIG_INITRAMFS_SOURCE="" in KBUILD_DIR
"${KERNEL_SRC}/scripts/config" --file "${KBUILD_DIR}/.config" --set-str CONFIG_INITRAMFS_SOURCE ""
make -C "${KERNEL_SRC}" O="${KBUILD_DIR}" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig >/dev/null

# 3. Build embedded 6.1 DTB (reserving 0x00a80000..0x00abffff where embedded DTB resides)
dtc -I dtb -O dts -o "${WORK}/embed.dts" "${RAW_DTB}" 2>/dev/null
sed -i '1a /memreserve/ 0x0000000000a80000 0x0000000000040000;' "${WORK}/embed.dts"
cat >> "${WORK}/embed.dts" << 'EOF'

/ {
	memory {
		device_type = "memory";
		reg = <0x00 0x00a00000 0x00 0x3f600000>;
	};

	chosen {
		bootargs = "earlycon=uart8250,mmio32,0xfe660000 console=ttyFIQ0 usbcore.autosuspend=-1 printk.devkmsg=on androidboot.slot_suffix=_b androidboot.serialno=2BB0600001918269 rw rootwait";
	};
};
EOF
dtc -I dts -O dtb -o "${EMBED_DTB}" "${WORK}/embed.dts" 2>/dev/null

# 4. Assemble self-extracting ARM64 Image.bootb:
#    +0x000000 : zglue.bin (ARM64 Image header + strictly-aligned LZ4 decompressor stub)
#    +0x001000 : stage1_embedded.dtb (6.1 DTB)
#    +0x040000 : Image.lz4 (decompresses at boot to 0x02400000)
python3 - "${ZGLUE_BIN}" "${EMBED_DTB}" "${SELF_LZ4}" "${WRAPPED_KERNEL}" << 'PY'
import struct, sys

zglue_p, dtb_p, lz4_p, out_p = sys.argv[1:5]
zglue = open(zglue_p, "rb").read()
dtb   = open(dtb_p, "rb").read()
lz4   = open(lz4_p, "rb").read()

DTB_OFF = 0x001000
LZ4_OFF = 0x040000
assert len(zglue) <= DTB_OFF, "zglue.bin exceeds 4 KiB"
assert DTB_OFF + len(dtb) <= LZ4_OFF, "Embedded 6.1 DTB exceeds 252 KiB slot"

total_sz = (LZ4_OFF + len(lz4) + 0xfff) & ~0xfff
prefix = bytearray(LZ4_OFF)
prefix[:len(zglue)] = zglue
prefix[DTB_OFF:DTB_OFF + len(dtb)] = dtb

# Patch ARM64 Image header image_size (+0x10) and _zglue_lz4_size (+0x80)
struct.pack_into("<Q", prefix, 0x10, (total_sz + 0x1fffff) & ~0x1fffff)
struct.pack_into("<Q", prefix, 0x80, len(lz4))

with open(out_p, "wb") as f:
    f.write(prefix)
    f.write(lz4)
    if total_sz > LZ4_OFF + len(lz4):
        f.write(b"\x00" * (total_sz - (LZ4_OFF + len(lz4))))
PY

# 5. Pack stock 4.19 board DTBs into resource.img (without logo_kernel*.bmp so U-Boot VOP2 stays off)
STOCK_BOOT_SRC=""
for cand in "${ROOT_DIR}/backup/x3s/boot_b.img" "${ROOT_DIR}/backup/x3s/boot_a.img"; do
    if [ -f "${cand}" ]; then
        STOCK_BOOT_SRC="${cand}"
        break
    fi
done

RES_STAGE="${WORK}/res_stage"
mkdir -p "${RES_STAGE}"
if [ -n "${STOCK_BOOT_SRC}" ]; then
    dumpimage -T flat_dt -p 0 -o "${STOCK_FDT}" "${STOCK_BOOT_SRC}" >/dev/null
    dumpimage -T flat_dt -p 2 -o "${WORK}/stock_res.img" "${STOCK_BOOT_SRC}" >/dev/null
    (cd "${WORK}" && "${RESOURCE_TOOL}" --unpack --image=stock_res.img >/dev/null)
    for dtb_f in "${WORK}/out/"*.dtb; do
        [ -f "${dtb_f}" ] && cp -f "${dtb_f}" "${RES_STAGE}/"
    done
else
    cp -f "${EMBED_DTB}" "${STOCK_FDT}"
    cp -f "${EMBED_DTB}" "${RES_STAGE}/rk-kernel.dtb"
fi
(cd "${RES_STAGE}" && "${RESOURCE_TOOL}" --pack --image="${RESOURCE_IMG}" *.dtb >/dev/null)

# 6. Assemble uncompressed 3-subimage U-Boot FIT (fdt + kernel + resource, matching stock boot_b.img)
cat > "${FIT_ITS}" << EOF
/dts-v1/;

/ {
    description = "OpenPenOS Self-Extracting LZ4 Glue FIT (${BOARD})";
    #address-cells = <1>;

    images {
        fdt {
            description = "U-Boot Board DT (${BOARD})";
            data = /incbin/("${STOCK_FDT}");
            type = "flat_dt";
            arch = "arm64";
            compression = "none";
            load = <0xffffff00>;
            hash {
                algo = "sha256";
            };
        };
        kernel {
            description = "OpenPenOS 6.1.172 Self-Extracting zImage + OpenPenBoot Initramfs";
            data = /incbin/("${WRAPPED_KERNEL}");
            type = "kernel";
            arch = "arm64";
            os = "linux";
            compression = "none";
            load = <0xffffff01>;
            entry = <0xffffff01>;
            hash {
                algo = "sha256";
            };
        };
        resource {
            description = "Rockchip RSCE Resource (board DTBs without boot logo)";
            data = /incbin/("${RESOURCE_IMG}");
            type = "multi";
            arch = "arm64";
            compression = "none";
            hash {
                algo = "sha256";
            };
        };
    };

    configurations {
        default = "conf";
        conf {
            description = "OpenPenOS (${BOARD})";
            rollback-index = <0x0>;
            fdt = "fdt";
            kernel = "kernel";
            multi = "resource";
        };
    };
};
EOF

mkimage -f "${FIT_ITS}" -E -B 0x200 -p 0x800 "${FIT_IMG}" >/dev/null

SIZE="$(stat -c '%s' "${FIT_IMG}")"
if [ "${SIZE}" -gt "${MAX_BYTES}" ]; then
    echo "ERROR: ${FIT_IMG} (${SIZE} bytes) exceeds 16 MiB boot_b limit (${MAX_BYTES} bytes)!" >&2
    exit 1
fi

echo "[boot_b] Built uncompressed LZ4-zGlue FIT ${FIT_IMG} ($((SIZE / 1024)) KiB / 16384 KiB):"
ls -lh "${SELF_KERNEL}" "${SELF_LZ4}" "${WRAPPED_KERNEL}" "${FIT_IMG}"
