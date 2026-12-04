#!/usr/bin/env bash
set -euo pipefail

# Reproducible Debian Bookworm arm64 sysroot builder for cross-compiling OpenFalcon
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSROOT="${SYSROOT:-${ROOT_DIR}/build/bookworm-sysroot}"

if [ -f "${SYSROOT}/usr/include/cairo/cairo.h" ] && \
   [ -f "${SYSROOT}/usr/include/alsa/asoundlib.h" ] && \
   [ -f "${SYSROOT}/usr/include/opencv4/opencv2/video/tracking.hpp" ] && \
   [ -f "${SYSROOT}/usr/include/KHR/khrplatform.h" ] && \
   [ -f "${SYSROOT}/usr/include/EGL/egl.h" ] && \
   [ -f "${SYSROOT}/usr/include/GLES2/gl2.h" ] && \
   [ -f "${SYSROOT}/usr/lib/aarch64-linux-gnu/libwayland-client.so" ] && \
   [ -f "${SYSROOT}/usr/lib/aarch64-linux-gnu/libopencv_video.so" ] && \
   [ -f "${SYSROOT}/usr/lib/aarch64-linux-gnu/libbsd.so.0" -o -f "${SYSROOT}/lib/aarch64-linux-gnu/libbsd.so.0" ] && \
   [ -f "${SYSROOT}/usr/lib/aarch64-linux-gnu/libEGL.so" ] && \
   [ -f "${SYSROOT}/usr/lib/aarch64-linux-gnu/libGLESv2.so" ]; then
    echo "[sysroot] Debian Bookworm arm64 sysroot already ready at ${SYSROOT}"
    exit 0
fi

echo "[sysroot] Preparing Debian Bookworm arm64 sysroot at ${SYSROOT}..."
mkdir -p "${SYSROOT}"
TMP_DEB_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DEB_DIR}"' EXIT

python3 - "${TMP_DEB_DIR}" "${SYSROOT}" << 'PY'
import gzip, os, sys, urllib.request

out_dir, sysroot = sys.argv[1], sys.argv[2]
stamp_path = os.path.join(sysroot, ".installed_pkgs")
installed = set()
if os.path.exists(stamp_path):
    installed = set(open(stamp_path).read().split())
mirrors = [
    os.environ.get("DEBIAN_MIRROR", "https://mirrors.ustc.edu.cn/debian"),
    "https://mirrors.tuna.tsinghua.edu.cn/debian",
    "http://deb.debian.org/debian",
]
wanted = {
    "libc6", "libc6-dev", "linux-libc-dev", "libstdc++6", "libgcc-s1",
    "libwayland-client0", "libwayland-cursor0", "libwayland-egl1", "libwayland-server0", "libwayland-dev",
    "libegl1", "libegl-dev", "libgles2", "libgles-dev", "libgl1", "libgl-dev", "libglx0", "libglx-dev",
    "libglvnd0", "libglvnd-dev", "libglvnd-core-dev", "mesa-common-dev", "libgbm1", "libgbm-dev", "libdrm2", "libdrm-dev",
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
    "libbsd0", "libmd0",
    "libasound2", "libasound2-dev",
    "libopencv-core406", "libopencv-imgproc406", "libopencv-flann406",
    "libopencv-features2d406", "libopencv-calib3d406", "libopencv-video406", "libopencv-dnn406",
    "libopencv-core-dev", "libopencv-imgproc-dev", "libopencv-flann-dev",
    "libopencv-features2d-dev", "libopencv-calib3d-dev", "libopencv-video-dev",
    "libtbb12", "libtbbmalloc2", "libtbbbind-2-5", "libhwloc15",
    "libblas3", "liblapack3", "libgfortran5", "libprotobuf32", "libprotobuf-lite32",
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
    if pkg in wanted and pkg not in installed and fn:
        dest = os.path.join(out_dir, f"{pkg}__{os.path.basename(fn)}")
        urllib.request.urlretrieve(f"{used_mirror}/{fn}", dest)
PY

shopt -s nullglob
for deb in "${TMP_DEB_DIR}"/*.deb; do
    pkg_name="$(basename "${deb}" | sed 's/__.*//')"
    if command -v dpkg-deb >/dev/null 2>&1; then
        dpkg-deb -x "${deb}" "${SYSROOT}"
    elif command -v bsdtar >/dev/null 2>&1; then
        bsdtar -xOf "${deb}" 'data.tar*' | bsdtar -xf - -C "${SYSROOT}"
    else
        (
            work_deb="$(mktemp -d)"
            cd "${work_deb}"
            ar x "${deb}"
            tar -xf data.tar* -C "${SYSROOT}"
            rm -rf "${work_deb}"
        )
    fi
    echo "${pkg_name}" >> "${SYSROOT}/.installed_pkgs"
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
rm -f "${LIBDIR}/libc.so" "${LIBDIR}/libm.so"
cat > "${LIBDIR}/libc.so" << 'EOF'
OUTPUT_FORMAT(elf64-littleaarch64)
GROUP ( libc.so.6 libc_nonshared.a AS_NEEDED ( ld-linux-aarch64.so.1 ) )
EOF

cat > "${LIBDIR}/libm.so" << 'EOF'
OUTPUT_FORMAT(elf64-littleaarch64)
GROUP ( libm.so.6 )
EOF

[ -e "${LIBDIR}/libstdc++.so.6" ] && ln -sfn libstdc++.so.6 "${LIBDIR}/libstdc++.so"
[ -e "${SYSROOT}/lib/aarch64-linux-gnu/libgcc_s.so.1" ] && ln -sfn ../../../lib/aarch64-linux-gnu/libgcc_s.so.1 "${LIBDIR}/libgcc_s.so.1"
[ -e "${LIBDIR}/blas/libblas.so.3" ] && ln -sfn blas/libblas.so.3 "${LIBDIR}/libblas.so.3"
[ -e "${LIBDIR}/lapack/liblapack.so.3" ] && ln -sfn lapack/liblapack.so.3 "${LIBDIR}/liblapack.so.3"

echo "[sysroot] Ready at ${SYSROOT}"
