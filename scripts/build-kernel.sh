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

cp -f "${BUILD_DIR}/arch/arm64/boot/Image" "${OUT_DIR}/Image"
lz4 -l -9 -f "${OUT_DIR}/Image" "${OUT_DIR}/Image.lz4"
cp -f "${BUILD_DIR}/arch/arm64/boot/dts/rockchip/${DTB_NAME}" "${OUT_DIR}/${DTB_NAME}"

echo "[kernel] Output artifacts in ${OUT_DIR}:"
ls -lh "${OUT_DIR}/Image" "${OUT_DIR}/Image.lz4" "${OUT_DIR}/${DTB_NAME}"
