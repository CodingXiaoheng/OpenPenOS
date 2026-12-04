#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCES_DIR="${ROOT_DIR}/sources"
KERNEL_DIR="${SOURCES_DIR}/kernel"

# Official Rockchip Linux 6.1 LTS repository & branch
KERNEL_REPO="${KERNEL_REPO:-https://github.com/rockchip-linux/kernel.git}"
KERNEL_BRANCH="${KERNEL_BRANCH:-develop-6.1}"
# Optional local Rockchip kernel directory to seed objects before resetting hard to clean upstream
LOCAL_KERNEL_CACHE="${LOCAL_KERNEL_CACHE:-}"

echo "[bootstrap] Checking host build prerequisites..."
REQUIRED_TOOLS=(git make gcc aarch64-linux-gnu-gcc dtc mkimage bc flex bison lz4 zstd cpio)
MISSING=()
for t in "${REQUIRED_TOOLS[@]}"; do
    if ! command -v "$t" >/dev/null 2>&1; then
        MISSING+=("$t")
    fi
done
if [ "${#MISSING[@]}" -gt 0 ]; then
    echo "ERROR: Missing required host tools: ${MISSING[*]}" >&2
    exit 1
fi

mkdir -p "${SOURCES_DIR}"

if [ ! -f "${KERNEL_DIR}/Makefile" ]; then
    rm -rf "${KERNEL_DIR}"
    if [ -n "${LOCAL_KERNEL_CACHE}" ] && [ -d "${LOCAL_KERNEL_CACHE}/.git" ]; then
        echo "[bootstrap] Copying independent git tree from local cache and resetting to pristine upstream..."
        cp -a "${LOCAL_KERNEL_CACHE}" "${KERNEL_DIR}"
        git -C "${KERNEL_DIR}" remote set-url origin "${KERNEL_REPO}"
        git -C "${KERNEL_DIR}" reset --hard "origin/${KERNEL_BRANCH}"
        git -C "${KERNEL_DIR}" clean -fdx
    else
        echo "[bootstrap] Cloning standalone Rockchip kernel (${KERNEL_BRANCH}) into sources/kernel..."
        for attempt in 1 2 3; do
            if git -c http.version=HTTP/1.1 clone --depth=1 --single-branch --branch "${KERNEL_BRANCH}" "${KERNEL_REPO}" "${KERNEL_DIR}"; then
                break
            fi
            echo "[bootstrap] Clone attempt ${attempt} interrupted; retrying..."
            rm -rf "${KERNEL_DIR}"
            sleep 2
        done
    fi
fi

if [ ! -f "${KERNEL_DIR}/Makefile" ]; then
    echo "ERROR: Failed to prepare ${KERNEL_DIR}" >&2
    exit 1
fi

# Verify completely clean upstream working tree before applying OpenPenOS patches
echo "[bootstrap] Kernel base commit: $(git -C "${KERNEL_DIR}" log -1 --oneline)"

PATCH_DIR="${ROOT_DIR}/patches/kernel-6.1"
if compgen -G "${PATCH_DIR}/*.patch" > /dev/null; then
    echo "[bootstrap] Checking kernel patches..."
    for p in "${PATCH_DIR}"/*.patch; do
        if git -C "${KERNEL_DIR}" apply --check "$p" 2>/dev/null; then
            echo "  Applying $(basename "$p")..."
            git -C "${KERNEL_DIR}" apply "$p"
        else
            echo "  Skipping $(basename "$p") (already applied)."
        fi
    done
fi

RTL8723DS_DIR="${SOURCES_DIR}/rtl8723ds"
RTL8723DS_REPO="${RTL8723DS_REPO:-https://github.com/lwfinger/rtl8723ds.git}"
if [ ! -f "${RTL8723DS_DIR}/Makefile" ]; then
    echo "[bootstrap] Cloning standalone lwfinger/rtl8723ds into sources/rtl8723ds..."
    rm -rf "${RTL8723DS_DIR}"
    git -c http.version=HTTP/1.1 clone --depth=1 "${RTL8723DS_REPO}" "${RTL8723DS_DIR}"
fi
echo "[bootstrap] RTL8723DS commit: $(git -C "${RTL8723DS_DIR}" log -1 --oneline)"

if [ -f "${ROOT_DIR}/.gitmodules" ]; then
    echo "[bootstrap] Initializing git submodules..."
    git -C "${ROOT_DIR}" submodule update --init --recursive
fi

"${ROOT_DIR}/scripts/setup-bookworm-sysroot.sh"

echo "[bootstrap] Ready."
