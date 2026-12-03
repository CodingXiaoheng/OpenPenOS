#!/usr/bin/env bash
set -euo pipefail

# Reproducible Debian Bookworm arm64 minbase builder for /userdisk/.openpenos_root
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_TAR="${ROOT_DIR}/out/openpenos-debian-bookworm-arm64.tar.zst"
STAGE_DIR="${ROOT_DIR}/build/debian-rootfs"
DEBIAN_MIRROR="${DEBIAN_MIRROR:-https://deb.debian.org/debian}"

if [ "$(id -u)" -ne 0 ]; then
    echo "Usage: sudo $0  (debootstrap requires root or fakeroot privileges)" >&2
    exit 1
fi

mkdir -p "$(dirname "${OUT_TAR}")" "${STAGE_DIR}"

if [ ! -x "${STAGE_DIR}/bin/bash" ]; then
    echo "[rootfs] Bootstrapping Debian bookworm arm64 minbase..."
    debootstrap --arch=arm64 --variant=minbase \
        --include=systemd,systemd-sysv,udev,dbus,openssh-server,iproute2,iputils-ping,alsa-utils,i2c-tools,evtest,v4l-utils,procps,kmod,less,nano,ca-certificates \
        bookworm "${STAGE_DIR}" "${DEBIAN_MIRROR}"
fi

echo "[rootfs] Applying embedded flash-wear & low-RAM optimizations..."
echo "openpenos" > "${STAGE_DIR}/etc/hostname"

# Volatile journald (max 8 MiB in RAM, zero background eMMC writes)
mkdir -p "${STAGE_DIR}/etc/systemd/journald.conf.d"
cat > "${STAGE_DIR}/etc/systemd/journald.conf.d/10-volatile.conf" << 'EOF'
[Journal]
Storage=volatile
RuntimeMaxUse=8M
EOF

# Mount /tmp and /var/log on tmpfs
cat > "${STAGE_DIR}/etc/fstab" << 'EOF'
tmpfs /tmp     tmpfs nosuid,nodev,size=128M 0 0
tmpfs /var/log tmpfs nosuid,nodev,size=16M  0 0
EOF

# Disable unnecessary background timers
chroot "${STAGE_DIR}" systemctl mask apt-daily.timer apt-daily-upgrade.timer e2scrub_all.timer 2>/dev/null || true

tar --numeric-owner -C "${STAGE_DIR}" -I 'zstd -T0 -10' -cf "${OUT_TAR}" .
echo "[rootfs] Packaged Debian rootfs archive: ${OUT_TAR}"
ls -lh "${OUT_TAR}"
