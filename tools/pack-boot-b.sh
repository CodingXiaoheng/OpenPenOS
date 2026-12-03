#!/usr/bin/env bash
set -euo pipefail

# Build flashable U-Boot external-data FIT image for 16 MiB boot_b partition
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
OUT_DIR="${ROOT_DIR}/out/${BOARD}"
INITRAMFS="${OUT_DIR}/initramfs.cpio.gz"
DTB="${OUT_DIR}/rk3566-${BOARD}.dtb"
KERNEL="${OUT_DIR}/Image"
KERNEL_LZMA="${OUT_DIR}/Image.lzma"
FIT_ITS="${OUT_DIR}/boot_b.its"
FIT_IMG="${OUT_DIR}/boot_b.img"
MAX_BYTES=$((16 * 1024 * 1024))

if [ ! -f "${KERNEL}" ] || [ ! -f "${DTB}" ]; then
    echo "ERROR: Kernel Image or DTB missing in ${OUT_DIR}. Run 'make kernel' first." >&2
    exit 1
fi
if [ ! -f "${INITRAMFS}" ]; then
    "${ROOT_DIR}/tools/build-initramfs.sh"
fi

if [ ! -f "${KERNEL_LZMA}" ] || [ "${KERNEL}" -nt "${KERNEL_LZMA}" ]; then
    echo "[boot_b] Compressing Kernel Image with LZMA for compact 16 MiB boot_b FIT..."
    lzma -9 -c "${KERNEL}" > "${KERNEL_LZMA}"
fi

cat > "${FIT_ITS}" << EOF
/dts-v1/;

/ {
    description = "OpenPenOS Dual-Boot FIT Image (${BOARD})";
    #address-cells = <1>;

    images {
        fdt {
            description = "OpenPenOS Device Tree (${BOARD})";
            data = /incbin/("${DTB}");
            type = "flat_dt";
            arch = "arm64";
            compression = "none";
            load = <0x08300000>;
            hash {
                algo = "sha256";
            };
        };
        kernel {
            description = "OpenPenOS Linux 6.1 Kernel";
            data = /incbin/("${KERNEL_LZMA}");
            type = "kernel";
            arch = "arm64";
            os = "linux";
            compression = "lzma";
            load = <0x00a80000>;
            entry = <0x00a80000>;
            hash {
                algo = "sha256";
            };
        };
        ramdisk {
            description = "OpenPenBoot Dual-Boot Initramfs";
            data = /incbin/("${INITRAMFS}");
            type = "ramdisk";
            arch = "arm64";
            os = "linux";
            compression = "none";
            load = <0x0a200000>;
            hash {
                algo = "sha256";
            };
        };
    };

    configurations {
        default = "conf";
        conf {
            description = "OpenPenBoot (${BOARD})";
            rollback-index = <0x0>;
            fdt = "fdt";
            kernel = "kernel";
            ramdisk = "ramdisk";
        };
    };
};
EOF

mkimage -f "${FIT_ITS}" -E -p 0x800 "${FIT_IMG}" >/dev/null

SIZE="$(stat -c '%s' "${FIT_IMG}")"
if [ "${SIZE}" -gt "${MAX_BYTES}" ]; then
    echo "ERROR: ${FIT_IMG} (${SIZE} bytes) exceeds 16 MiB boot_b limit (${MAX_BYTES} bytes)!" >&2
    exit 1
fi

echo "[boot_b] Built ${FIT_IMG} ($((SIZE / 1024)) KiB / 16384 KiB):"
ls -lh "${FIT_IMG}"
