#!/usr/bin/env bash
set -euo pipefail

# Reproducible Debian Bookworm arm64 sysroot builder for cross-compiling OpenFalcon
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSROOT="${SYSROOT:-${ROOT_DIR}/build/bookworm-sysroot}"

if [ -f "${SYSROOT}/usr/include/cairo/cairo.h" ] && [ -f "${SYSROOT}/usr/lib/aarch64-linux-gnu/libwayland-client.so" ]; then
    echo "[sysroot] Debian Bookworm arm64 sysroot already ready at ${SYSROOT}"
    exit 0
fi

echo "[sysroot] Preparing Debian Bookworm arm64 sysroot at ${SYSROOT}..."
mkdir -p "${SYSROOT}"
TMP_DEB_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DEB_DIR}"' EXIT

python3 - "${TMP_DEB_DIR}" << 'PY'
import gzip, os, sys, urllib.request

out_dir = sys.argv[1]
mirrors = [
    os.environ.get("DEBIAN_MIRROR", "https://mirrors.tuna.tsinghua.edu.cn/debian"),
    "http://deb.debian.org/debian",
]
wanted = {
    "libc6", "libc6-dev", "linux-libc-dev",
    "libwayland-client0", "libwayland-cursor0", "libwayland-egl1", "libwayland-server0", "libwayland-dev",
    "libffi8", "libffi-dev",
    "libcairo2", "libcairo-gobject2", "libcairo-script-interpreter2", "libcairo2-dev",
    "libpixman-1-0", "libpixman-1-dev",
    "libfreetype6", "libfreetype-dev",
    "libfontconfig1", "libfontconfig-dev",
    "libpng16-16", "libpng-dev",
    "libjpeg62-turbo", "libjpeg62-turbo-dev",
    "zlib1g", "zlib1g-dev",
    "libexpat1", "libexpat1-dev",
    "libbrotli1", "libbrotli-dev",
    "libxcb1", "libxcb1-dev",
    "libxcb-render0", "libxcb-render0-dev",
    "libxcb-shm0", "libxcb-shm0-dev",
    "libx11-6", "libx11-dev",
    "libxext6", "libxext-dev",
    "libxrender1", "libxrender-dev",
    "libxau6", "libxau-dev",
    "libxdmcp6", "libxdmcp-dev",
    "x11proto-dev",
}

pkgs_raw = None
used_mirror = None
for m in mirrors:
    try:
        with urllib.request.urlopen(f"{m}/dists/bookworm/main/binary-arm64/Packages.gz", timeout=25) as r:
            pkgs_raw = gzip.decompress(r.read()).decode("utf-8", errors="replace")
        used_mirror = m
        break
    except Exception as exc:
        print(f"[sysroot] Mirror {m} failed: {exc}", file=sys.stderr)

if not pkgs_raw:
    raise SystemExit("Failed to fetch Debian Bookworm arm64 Packages.gz")

for stanza in pkgs_raw.split("\n\n"):
    pkg = fn = None
    for line in stanza.splitlines():
        if line.startswith("Package: "):
            pkg = line[9:].strip()
        elif line.startswith("Filename: "):
            fn = line[10:].strip()
    if pkg in wanted and fn:
        dest = os.path.join(out_dir, os.path.basename(fn))
        urllib.request.urlretrieve(f"{used_mirror}/{fn}", dest)
PY

for deb in "${TMP_DEB_DIR}"/*.deb; do
    dpkg-deb -x "${deb}" "${SYSROOT}"
done

LIBDIR="${SYSROOT}/usr/lib/aarch64-linux-gnu"
# Fix absolute symlinks into relative symlinks inside sysroot
find "${LIBDIR}" -maxdepth 1 -type l | while read -r lnk; do
    target="$(readlink "${lnk}")"
    case "${target}" in
        /lib/aarch64-linux-gnu/*)
            ln -sfn "../../../lib/aarch64-linux-gnu/$(basename "${target}")" "${lnk}"
            ;;
        /usr/lib/aarch64-linux-gnu/*)
            ln -sfn "$(basename "${target}")" "${lnk}"
            ;;
    esac
done

# Rewrite GNU ld scripts to use sysroot-relative library names (avoids host /lib pollution)
cat > "${LIBDIR}/libc.so" << 'EOF'
OUTPUT_FORMAT(elf64-littleaarch64)
GROUP ( libc.so.6 libc_nonshared.a AS_NEEDED ( ld-linux-aarch64.so.1 ) )
EOF

cat > "${LIBDIR}/libm.so" << 'EOF'
OUTPUT_FORMAT(elf64-littleaarch64)
GROUP ( libm.so.6 )
EOF

echo "[sysroot] Ready at ${SYSROOT}"
