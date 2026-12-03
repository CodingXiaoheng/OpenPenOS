#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
OUT_DIR="${ROOT_DIR}/out/${BOARD}"
INITRAMFS="${INITRAMFS:-${OUT_DIR}/initramfs.cpio.gz}"
DTB="${OUT_DIR}/rk3566-${BOARD}.dtb"
KERNEL="${OUT_DIR}/Image"
KERNEL_GZ="${OUT_DIR}/Image.gz"
FIT_ITS="${OUT_DIR}/ramboot.its"
FIT_ITB="${OUT_DIR}/ramboot.itb"

if [ ! -f "${KERNEL}" ] || [ ! -f "${DTB}" ]; then
    echo "ERROR: Kernel Image or DTB missing in ${OUT_DIR}. Run 'make kernel' first." >&2
    exit 1
fi

if [ ! -f "${KERNEL_GZ}" ] || [ "${KERNEL}" -nt "${KERNEL_GZ}" ]; then
    echo "[ramboot] Compressing Kernel Image with gzip for fast USB Fastboot transfer..."
    gzip -9 -c "${KERNEL}" > "${KERNEL_GZ}"
fi

# Generate minimal fallback initramfs stub if none exists yet
if [ ! -f "${INITRAMFS}" ]; then
    echo "[ramboot] Creating minimal switch_root initramfs stub..."
    TMP_INIT="$(mktemp -d)"
    trap 'rm -rf "${TMP_INIT}"' EXIT
    mkdir -p "${TMP_INIT}"/{bin,sbin,proc,sys,dev,run,mnt/userdisk,newroot}
    cat > "${TMP_INIT}/init" << 'EOF'
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
echo "<6>[openpenos-init] Waiting for /dev/mmcblk1p14..." > /dev/kmsg
for i in $(seq 1 50); do
    [ -b /dev/mmcblk1p14 ] && break
    sleep 0.1
done
mount -t ext4 -o rw,relatime /dev/mmcblk1p14 /mnt/userdisk
if [ -x /mnt/userdisk/.openpenos_root/sbin/init ]; then
    mount --bind /mnt/userdisk/.openpenos_root /newroot
    exec switch_root /newroot /sbin/init
fi
echo "<3>[openpenos-init] .openpenos_root/sbin/init missing; rebooting in 5s..." > /dev/kmsg
sleep 5
reboot -f
EOF
    chmod +x "${TMP_INIT}/init"
    (cd "${TMP_INIT}" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "${INITRAMFS}")
fi

cat > "${FIT_ITS}" << EOF
/dts-v1/;

/ {
    description = "OpenPenOS Pure-RAM Development FIT (${BOARD})";
    #address-cells = <1>;

    images {
        kernel {
            description = "Rockchip Linux 6.1 Kernel";
            data = /incbin/("${KERNEL_GZ}");
            type = "kernel";
            arch = "arm64";
            os = "linux";
            compression = "gzip";
            load = <0x00a80000>;
            entry = <0x00a80000>;
            hash-1 { algo = "sha256"; };
        };
        fdt {
            description = "Device Tree (${BOARD})";
            data = /incbin/("${DTB}");
            type = "flat_dt";
            arch = "arm64";
            compression = "none";
            load = <0x08300000>;
            hash-1 { algo = "sha256"; };
        };
        ramdisk {
            description = "OpenPenOS Initramfs";
            data = /incbin/("${INITRAMFS}");
            type = "ramdisk";
            arch = "arm64";
            os = "linux";
            compression = "none";
            load = <0x0a200000>;
            hash-1 { algo = "sha256"; };
        };
    };

    configurations {
        default = "conf";
        conf {
            description = "Boot OpenPenOS (${BOARD})";
            kernel = "kernel";
            fdt = "fdt";
            ramdisk = "ramdisk";
        };
    };
};
EOF

mkimage -f "${FIT_ITS}" -E "${FIT_ITB}" >/dev/null
echo "[ramboot] Built ${FIT_ITB}:"
ls -lh "${FIT_ITB}"
