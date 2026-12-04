#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
BOARD_DIR="${ROOT_DIR}/boards/${BOARD}"
KERNEL_SRC="${ROOT_DIR}/sources/kernel"
BUILD_DIR="${ROOT_DIR}/build/kernel-${BOARD}"
OUT_DIR="${ROOT_DIR}/out/${BOARD}"
JOBS="${JOBS:-$(nproc)}"

if [ ! -d "${KERNEL_SRC}/.git" ]; then
    echo "ERROR: ${KERNEL_SRC} not found. Run ./scripts/bootstrap.sh first." >&2
    exit 1
fi
if [ ! -d "${BOARD_DIR}" ]; then
    echo "ERROR: Unknown board '${BOARD}' (${BOARD_DIR} missing)." >&2
    exit 1
fi

mkdir -p "${BUILD_DIR}" "${OUT_DIR}"

# Sync board DTS files into arch/arm64/boot/dts/rockchip/ symlink/copy cleanly
DTS_DST_DIR="${KERNEL_SRC}/arch/arm64/boot/dts/rockchip"
for dts in "${BOARD_DIR}/dts/"*.dts "${BOARD_DIR}/dts/"*.dtsi; do
    [ -e "$dts" ] || continue
    cp -f "$dts" "${DTS_DST_DIR}/$(basename "$dts")"
done

export ARCH=arm64
export CROSS_COMPILE=aarch64-linux-gnu-

if [ ! -f "${BUILD_DIR}/.config" ] || [ "${BOARD_DIR}/kernel_defconfig" -nt "${BUILD_DIR}/.config" ]; then
    echo "[kernel] Configuring kernel for ${BOARD}..."
    make -C "${KERNEL_SRC}" O="${BUILD_DIR}" rockchip_linux_defconfig
    "${KERNEL_SRC}/scripts/kconfig/merge_config.sh" -m -O "${BUILD_DIR}" \
        "${BUILD_DIR}/.config" "${BOARD_DIR}/kernel_defconfig"
    make -C "${KERNEL_SRC}" O="${BUILD_DIR}" olddefconfig
fi

DTB_NAME="rk3566-${BOARD}.dtb"
echo "[kernel] Building Image, modules, and rockchip/${DTB_NAME} (-j${JOBS})..."
make -C "${KERNEL_SRC}" O="${BUILD_DIR}" -j"${JOBS}" Image modules "rockchip/${DTB_NAME}"

rm -rf "${OUT_DIR}/modules"
make -C "${KERNEL_SRC}" O="${BUILD_DIR}" INSTALL_MOD_PATH="${OUT_DIR}/modules" INSTALL_MOD_STRIP=1 modules_install >/dev/null

KREL="$(make -s -C "${KERNEL_SRC}" O="${BUILD_DIR}" kernelrelease)"

# Build and install OpenPenOS out-of-tree hardware drivers
for drv_dir in "${ROOT_DIR}/drivers/touchscreen" "${ROOT_DIR}/drivers/camera"; do
    if [ -f "${drv_dir}/Makefile" ]; then
        echo "[kernel] Building out-of-tree driver $(basename "${drv_dir}")..."
        make -C "${drv_dir}" KDIR="${BUILD_DIR}" clean >/dev/null 2>&1 || true
        make -C "${drv_dir}" KDIR="${BUILD_DIR}" -j"${JOBS}"
        make -C "${BUILD_DIR}" M="${drv_dir}" \
            INSTALL_MOD_PATH="${OUT_DIR}/modules" INSTALL_MOD_STRIP=1 modules_install >/dev/null
        make -C "${drv_dir}" KDIR="${BUILD_DIR}" clean >/dev/null 2>&1 || true
    fi
done

if [ -f "${ROOT_DIR}/sources/rtl8723ds/Makefile" ]; then
    echo "[kernel] Building out-of-tree RTL8723DS SDIO Wi-Fi driver..."
    make -C "${ROOT_DIR}/sources/rtl8723ds" -j"${JOBS}" \
        ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
        KCFLAGS="-Wno-error" KSRC="${BUILD_DIR}" modules
    make -C "${BUILD_DIR}" M="${ROOT_DIR}/sources/rtl8723ds" \
        INSTALL_MOD_PATH="${OUT_DIR}/modules" INSTALL_MOD_STRIP=1 modules_install >/dev/null
fi

if command -v depmod >/dev/null 2>&1; then
    depmod -b "${OUT_DIR}/modules" "${KREL}"
fi

cp -f "${BUILD_DIR}/arch/arm64/boot/Image" "${OUT_DIR}/Image"
lz4 -l -9 -f "${OUT_DIR}/Image" "${OUT_DIR}/Image.lz4"
cp -f "${BUILD_DIR}/arch/arm64/boot/dts/rockchip/${DTB_NAME}" "${OUT_DIR}/${DTB_NAME}"

echo "[kernel] Output artifacts in ${OUT_DIR}:"
ls -lh "${OUT_DIR}/Image" "${OUT_DIR}/Image.lz4" "${OUT_DIR}/${DTB_NAME}"
