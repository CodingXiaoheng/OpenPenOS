#!/usr/bin/env bash
set -euo pipefail

# Reproducible Youdao R3 (ARMv7 Cortex-A7 + uClibc-ng) sysroot and static
# graphics dependency builder (FreeType + Pixman + Cairo, zero fontconfig/X11/Wayland).
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TOOLCHAIN_TARBALL_LOCAL="${TOOLCHAIN_TARBALL_LOCAL:-${ROOT_DIR}/../armv7-eabihf--uclibc--stable-2021.11-1.tar.bz2}"
TOOLCHAIN_URL="${TOOLCHAIN_URL:-https://toolchains.bootlin.com/downloads/releases/toolchains/armv7-eabihf/tarballs/armv7-eabihf--uclibc--stable-2021.11-1.tar.bz2}"

TOOLCHAIN_DIR="${R3_TOOLCHAIN_DIR:-${ROOT_DIR}/build/r3-toolchain}"
SYSROOT="${R3_SYSROOT:-${ROOT_DIR}/build/r3-sysroot}"
DEPS_DIR="${R3_DEPS_DIR:-${ROOT_DIR}/build/r3-deps}"
DL_DIR="${ROOT_DIR}/build/.dl"
SRC_DIR="${ROOT_DIR}/build/.r3-src"
SCRATCH_R3_STOCK="${R3_STOCK_CACHE:-${ROOT_DIR}/build/.r3-stock-cache}"
ADB_SERIAL="${ADB_SERIAL:-}"

DEBIAN_MIRROR="${DEBIAN_MIRROR:-https://mirrors.tuna.tsinghua.edu.cn/debian/pool/main}"

STAMP_FILE="${DEPS_DIR}/.r3_sdk_ready_v1"
if [ -f "${STAMP_FILE}" ] && \
   [ -x "${TOOLCHAIN_DIR}/bin/arm-linux-g++" ] && \
   [ -f "${SYSROOT}/lib/libc.so.0" ] && \
   [ -f "${SYSROOT}/usr/lib/libdrm.so" ] && \
   [ -f "${SYSROOT}/usr/lib/libts.so" ] && \
   [ -f "${SYSROOT}/usr/lib/libjpeg.so" ] && \
   [ -f "${SYSROOT}/usr/lib/libpng16.so" ] && \
   [ -f "${SYSROOT}/usr/lib/libz.so" ] && \
   [ -f "${DEPS_DIR}/lib/libcairo.a" ] && \
   [ -f "${DEPS_DIR}/lib/libpixman-1.a" ] && \
   [ -f "${DEPS_DIR}/lib/libfreetype.a" ] && \
   [ -f "${DEPS_DIR}/include/cairo/cairo-ft.h" ] && \
   [ -f "${DEPS_DIR}/include/jpeglib.h" ] && \
   [ -f "${DEPS_DIR}/include/xf86drmMode.h" ] && \
   [ -f "${DEPS_DIR}/include/tslib.h" ]; then
    echo "[r3-sdk] Already ready at ${TOOLCHAIN_DIR}, ${SYSROOT}, ${DEPS_DIR}"
    exit 0
fi

mkdir -p "${DL_DIR}" "${SRC_DIR}" "${TOOLCHAIN_DIR}" "${SYSROOT}" "${DEPS_DIR}/include" "${DEPS_DIR}/lib/pkgconfig"

# ---------------------------------------------------------------------------
# 1. Toolchain: extract and relocate Bootlin armv7-eabihf uClibc 2021.11-1
# ---------------------------------------------------------------------------
if [ ! -x "${TOOLCHAIN_DIR}/bin/arm-linux-g++" ]; then
    TAR_PATH=""
    if [ -f "${TOOLCHAIN_TARBALL_LOCAL}" ]; then
        TAR_PATH="${TOOLCHAIN_TARBALL_LOCAL}"
    else
        TAR_PATH="${DL_DIR}/armv7-eabihf--uclibc--stable-2021.11-1.tar.bz2"
        if [ ! -s "${TAR_PATH}" ]; then
            echo "[r3-sdk] Downloading Bootlin toolchain..."
            curl -fsSL -o "${TAR_PATH}.tmp" "${TOOLCHAIN_URL}"
            mv -f "${TAR_PATH}.tmp" "${TAR_PATH}"
        fi
    fi
    echo "[r3-sdk] Extracting toolchain ${TAR_PATH} -> ${TOOLCHAIN_DIR}..."
    tar -xjf "${TAR_PATH}" --strip-components=1 -C "${TOOLCHAIN_DIR}"
    (cd "${TOOLCHAIN_DIR}" && ./relocate-sdk.sh)
fi

CC="${TOOLCHAIN_DIR}/bin/arm-linux-gcc"
CXX="${TOOLCHAIN_DIR}/bin/arm-linux-g++"
AR="${TOOLCHAIN_DIR}/bin/arm-linux-ar"
RANLIB="${TOOLCHAIN_DIR}/bin/arm-linux-ranlib"
STRIP="${TOOLCHAIN_DIR}/bin/arm-linux-strip"
PKG_CONFIG_REAL="$(command -v pkg-config)"

# ---------------------------------------------------------------------------
# 2. Sysroot: Buildroot base + exact R3 device runtime libraries
# ---------------------------------------------------------------------------
echo "[r3-sdk] Preparing R3 sysroot at ${SYSROOT}..."
rm -rf "${SYSROOT}"
mkdir -p "${SYSROOT}"
cp -a "${TOOLCHAIN_DIR}/arm-buildroot-linux-uclibcgnueabihf/sysroot/." "${SYSROOT}/"

fetch_r3_lib() {
    local remote_path="$1"
    local local_dest="$2"
    local cache_hint="$3"
    local adb_cmd=(adb)
    if [ -n "${ADB_SERIAL}" ]; then
        adb_cmd=(adb -s "${ADB_SERIAL}")
    fi
    if [ -n "${cache_hint}" ] && [ -s "${cache_hint}" ]; then
        cp -f "${cache_hint}" "${local_dest}"
        return 0
    fi
    if command -v adb >/dev/null 2>&1 && "${adb_cmd[@]}" get-state >/dev/null 2>&1; then
        "${adb_cmd[@]}" pull "${remote_path}" "${local_dest}" >/dev/null
        return 0
    fi
    echo "[r3-sdk] ERROR: Missing ${remote_path} (neither cached at '${cache_hint}' nor reachable via ADB${ADB_SERIAL:+ ${ADB_SERIAL}})" >&2
    return 1
}

fetch_r3_lib "/lib/ld-uClibc.so.1" "${SYSROOT}/lib/ld-uClibc.so.1" "${SCRATCH_R3_STOCK}/syslibs/ld-uClibc.so.1"
ln -sfn ld-uClibc.so.1 "${SYSROOT}/lib/ld-uClibc.so.0"

fetch_r3_lib "/lib/libc.so.1" "${SYSROOT}/lib/libc.so.1" "${SCRATCH_R3_STOCK}/syslibs/libc.so.1"
ln -sfn libc.so.1 "${SYSROOT}/lib/libc.so.0"

# Replace both /lib and /usr/lib libstdc++.so.6 copies with R3's exact library
fetch_r3_lib "/lib/libstdc++.so.6.0.28" "${SYSROOT}/usr/lib/libstdc++.so.6.0.28" "${SCRATCH_R3_STOCK}/libstdc++.so.6"
ln -sfn libstdc++.so.6.0.28 "${SYSROOT}/usr/lib/libstdc++.so.6"
ln -sfn libstdc++.so.6 "${SYSROOT}/usr/lib/libstdc++.so"
if [ -d "${SYSROOT}/lib" ]; then
    cp -f "${SYSROOT}/usr/lib/libstdc++.so.6.0.28" "${SYSROOT}/lib/libstdc++.so.6.0.28"
    ln -sfn libstdc++.so.6.0.28 "${SYSROOT}/lib/libstdc++.so.6"
fi

fetch_r3_lib "/lib/libgcc_s.so.1" "${SYSROOT}/lib/libgcc_s.so.1" "${SCRATCH_R3_STOCK}/syslibs/libgcc_s.so.1"
fetch_r3_lib "/lib/libatomic.so.1.2.0" "${SYSROOT}/lib/libatomic.so.1.2.0" "${SCRATCH_R3_STOCK}/syslibs/libatomic.so.1"
ln -sfn libatomic.so.1.2.0 "${SYSROOT}/lib/libatomic.so.1"
ln -sfn ../../lib/libatomic.so.1 "${SYSROOT}/usr/lib/libatomic.so"

fetch_r3_lib "/usr/lib/libdrm.so.2.4.0" "${SYSROOT}/usr/lib/libdrm.so.2.4.0" "${SCRATCH_R3_STOCK}/libdrm.so.2"
ln -sfn libdrm.so.2.4.0 "${SYSROOT}/usr/lib/libdrm.so.2"
ln -sfn libdrm.so.2 "${SYSROOT}/usr/lib/libdrm.so"

fetch_r3_lib "/usr/lib/libts.so.0.10.4" "${SYSROOT}/usr/lib/libts.so.0.10.4" "${SCRATCH_R3_STOCK}/libts.so.0"
ln -sfn libts.so.0.10.4 "${SYSROOT}/usr/lib/libts.so.0"
ln -sfn libts.so.0 "${SYSROOT}/usr/lib/libts.so"

fetch_r3_lib "/usr/lib/libpng16.so.16.37.0" "${SYSROOT}/usr/lib/libpng16.so.16.37.0" "${SCRATCH_R3_STOCK}/syslibs/libpng16.so.16"
ln -sfn libpng16.so.16.37.0 "${SYSROOT}/usr/lib/libpng16.so.16"
ln -sfn libpng16.so.16 "${SYSROOT}/usr/lib/libpng16.so"
ln -sfn libpng16.so "${SYSROOT}/usr/lib/libpng.so"

fetch_r3_lib "/usr/lib/libjpeg.so.8.2.2" "${SYSROOT}/usr/lib/libjpeg.so.8.2.2" "${SCRATCH_R3_STOCK}/syslibs/libjpeg.so.8"
ln -sfn libjpeg.so.8.2.2 "${SYSROOT}/usr/lib/libjpeg.so.8"
ln -sfn libjpeg.so.8 "${SYSROOT}/usr/lib/libjpeg.so"

fetch_r3_lib "/usr/lib/libz.so.1.2.11" "${SYSROOT}/usr/lib/libz.so.1.2.11" "${SCRATCH_R3_STOCK}/syslibs/libz.so.1"
ln -sfn libz.so.1.2.11 "${SYSROOT}/usr/lib/libz.so.1"
ln -sfn libz.so.1 "${SYSROOT}/usr/lib/libz.so"

fetch_r3_lib "/usr/lib/libcurl.so.4.7.0" "${SYSROOT}/usr/lib/libcurl.so.4.7.0" "${SCRATCH_R3_STOCK}/syslibs/libcurl.so.4"
ln -sfn libcurl.so.4.7.0 "${SYSROOT}/usr/lib/libcurl.so.4"
ln -sfn libcurl.so.4 "${SYSROOT}/usr/lib/libcurl.so"

# Rewrite GNU ld scripts in usr/lib so linker works cleanly both with --sysroot and with -L/${SYSROOT}/...
cat > "${SYSROOT}/usr/lib/libc.so" << 'EOF'
OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")
GROUP ( libc.so.1 uclibc_nonshared.a libpthread_nonshared.a AS_NEEDED ( ld-uClibc.so.1 ) )
EOF

# ---------------------------------------------------------------------------
# 3. Download upstream tarballs & stage headers / static libraries in DEPS_DIR
# ---------------------------------------------------------------------------
dl_pkg() {
    local subpath="$1"
    local filename
    filename="$(basename "${subpath}")"
    local local_name="${filename//%2B/+}"
    if [ ! -s "${DL_DIR}/${local_name}" ]; then
        echo "[r3-sdk] Downloading ${local_name}..."
        curl -fsSL --retry 2 -o "${DL_DIR}/${local_name}.tmp" "${DEBIAN_MIRROR}/${subpath}"
        mv -f "${DL_DIR}/${local_name}.tmp" "${DL_DIR}/${local_name}"
    fi
}

dl_pkg "z/zlib/zlib_1.2.11.dfsg.orig.tar.gz"
dl_pkg "libp/libpng1.6/libpng1.6_1.6.37.orig.tar.gz"
dl_pkg "libj/libjpeg-turbo/libjpeg-turbo_2.1.5.orig.tar.gz"
dl_pkg "libd/libdrm/libdrm_2.4.114.orig.tar.xz"
dl_pkg "t/tslib/tslib_1.22.orig.tar.xz"
dl_pkg "f/freetype/freetype_2.13.3+dfsg.orig.tar.xz"
dl_pkg "p/pixman/pixman_0.42.2.orig.tar.gz"
dl_pkg "c/cairo/cairo_1.18.4.orig.tar.xz"

rm -rf "${SRC_DIR}"/*

# --- zlib headers + pkg-config (link dynamically against SYSROOT libz.so.1) ---
tar -xf "${DL_DIR}/zlib_1.2.11.dfsg.orig.tar.gz" -C "${SRC_DIR}"
ZLIB_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'zlib-*' | head -n 1)"
(
    cd "${ZLIB_SRC}"
    CHOST=arm-linux CC="${CC}" AR="${AR}" RANLIB="${RANLIB}" \
        CFLAGS="--sysroot=${SYSROOT} -O2 -fPIC" \
        ./configure --prefix="${DEPS_DIR}" --shared >/dev/null
    cp -f zlib.h zconf.h "${DEPS_DIR}/include/"
    cat > "${DEPS_DIR}/lib/pkgconfig/zlib.pc" << EOF
prefix=${DEPS_DIR}
exec_prefix=\${prefix}
libdir=${SYSROOT}/usr/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: 1.2.11
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF
)

# --- libpng16 headers + pkg-config (link dynamically against SYSROOT libpng16.so.16) ---
tar -xf "${DL_DIR}/libpng1.6_1.6.37.orig.tar.gz" -C "${SRC_DIR}"
PNG_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'libpng*' | head -n 1)"
(
    cmake -S "${PNG_SRC}" -B "${SRC_DIR}/build-png" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_SYSTEM_NAME=Linux \
        -DCMAKE_SYSTEM_PROCESSOR=arm \
        -DCMAKE_C_COMPILER="${CC}" \
        -DCMAKE_SYSROOT="${SYSROOT}" \
        -DCMAKE_INSTALL_PREFIX="${DEPS_DIR}" \
        -DCMAKE_C_FLAGS="-O2 -fPIC -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard" \
        -DZLIB_INCLUDE_DIR="${DEPS_DIR}/include" \
        -DZLIB_LIBRARY="${SYSROOT}/usr/lib/libz.so" \
        -DPNG_SHARED=ON \
        -DPNG_STATIC=OFF \
        -DPNG_TESTS=OFF \
        -DPNG_HARDWARE_OPTIMIZATIONS=OFF >/dev/null
    cmake --build "${SRC_DIR}/build-png" --target genfiles --parallel >/dev/null 2>&1 || \
        cp -f "${PNG_SRC}/scripts/pnglibconf.h.prebuilt" "${SRC_DIR}/build-png/pnglibconf.h"
    mkdir -p "${DEPS_DIR}/include/libpng16"
    cp -f "${PNG_SRC}/png.h" "${PNG_SRC}/pngconf.h" "${SRC_DIR}/build-png/pnglibconf.h" "${DEPS_DIR}/include/libpng16/"
    ln -sfn libpng16/png.h "${DEPS_DIR}/include/png.h"
    ln -sfn libpng16/pngconf.h "${DEPS_DIR}/include/pngconf.h"
    ln -sfn libpng16/pnglibconf.h "${DEPS_DIR}/include/pnglibconf.h"
    cat > "${DEPS_DIR}/lib/pkgconfig/libpng16.pc" << EOF
prefix=${DEPS_DIR}
exec_prefix=\${prefix}
libdir=${SYSROOT}/usr/lib
includedir=\${prefix}/include/libpng16

Name: libpng
Description: Loads and saves PNG files
Version: 1.6.37
Requires.private: zlib
Libs: -L\${libdir} -lpng16
Libs.private: -lm -lz
Cflags: -I\${includedir}
EOF
    ln -sfn libpng16.pc "${DEPS_DIR}/lib/pkgconfig/libpng.pc"
)

# --- libjpeg-turbo headers (MUST use -DWITH_JPEG8=ON so JPEG_LIB_VERSION == 80, sizeof(jpeg_decompress_struct) == 488) ---
tar -xf "${DL_DIR}/libjpeg-turbo_2.1.5.orig.tar.gz" -C "${SRC_DIR}"
JPEG_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'libjpeg-turbo-*' | head -n 1)"
cmake -S "${JPEG_SRC}" -B "${SRC_DIR}/build-jpeg" \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR=arm \
    -DCMAKE_C_COMPILER="${CC}" \
    -DCMAKE_SYSROOT="${SYSROOT}" \
    -DCMAKE_INSTALL_PREFIX="${DEPS_DIR}" \
    -DWITH_JPEG8=ON \
    -DENABLE_SHARED=OFF \
    -DENABLE_STATIC=ON \
    -DWITH_TURBOJPEG=OFF \
    -DWITH_SIMD=OFF >/dev/null
cp -f "${JPEG_SRC}/jpeglib.h" "${JPEG_SRC}/jmorecfg.h" "${JPEG_SRC}/jerror.h" \
      "${SRC_DIR}/build-jpeg/jconfig.h" "${DEPS_DIR}/include/"

# Verify JPEG ABI 80 struct size matches R3 /usr/lib/libjpeg.so.8 (488 bytes)
cat > "${SRC_DIR}/chk_jpeg_abi.c" << 'EOF'
#include <stdio.h>
#include <jpeglib.h>
_Static_assert(JPEG_LIB_VERSION == 80, "Expected JPEG_LIB_VERSION == 80 for R3 libjpeg.so.8");
_Static_assert(sizeof(struct jpeg_decompress_struct) == 488, "Expected 32-bit jpeg_decompress_struct == 488 bytes");
int main(void) { return 0; }
EOF
"${CC}" --sysroot="${SYSROOT}" -I"${DEPS_DIR}/include" -c "${SRC_DIR}/chk_jpeg_abi.c" -o "${SRC_DIR}/chk_jpeg_abi.o"
echo "[r3-sdk] Verified R3 libjpeg.so.8 header ABI (JPEG_LIB_VERSION=80, sizeof=488)."

# --- libdrm + tslib headers ---
tar -xf "${DL_DIR}/libdrm_2.4.114.orig.tar.xz" -C "${SRC_DIR}"
DRM_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'libdrm-*' | head -n 1)"
mkdir -p "${DEPS_DIR}/include/libdrm" "${DEPS_DIR}/include/drm"
cp -f "${DRM_SRC}/xf86drm.h" "${DRM_SRC}/xf86drmMode.h" "${DEPS_DIR}/include/"
cp -f "${DRM_SRC}/include/drm/"*.h "${DEPS_DIR}/include/libdrm/"
cp -f "${DRM_SRC}/include/drm/"*.h "${DEPS_DIR}/include/drm/"

tar -xf "${DL_DIR}/tslib_1.22.orig.tar.xz" -C "${SRC_DIR}"
TS_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'tslib-*' | head -n 1)"
cp -f "${TS_SRC}/src/tslib.h" "${DEPS_DIR}/include/tslib.h"

# --- Common Meson cross-file and pkg-config wrapper ---
ARCH_FLAGS="'-O2', '-fPIC', '-fvisibility=hidden', '-ffunction-sections', '-fdata-sections', '-mcpu=cortex-a7', '-mfpu=neon-vfpv4', '-mfloat-abi=hard', '--sysroot=${SYSROOT}'"
cat > "${SRC_DIR}/pkg-config-r3.sh" << EOF
#!/usr/bin/env bash
export PKG_CONFIG_SYSROOT_DIR=""
export PKG_CONFIG_LIBDIR="${DEPS_DIR}/lib/pkgconfig"
export PKG_CONFIG_PATH="${DEPS_DIR}/lib/pkgconfig"
exec "${PKG_CONFIG_REAL}" "\$@"
EOF
chmod +x "${SRC_DIR}/pkg-config-r3.sh"

cat > "${SRC_DIR}/r3-cross.meson" << EOF
[binaries]
c = '${CC}'
cpp = '${CXX}'
ar = '${AR}'
strip = '${STRIP}'
pkg-config = '${SRC_DIR}/pkg-config-r3.sh'

[built-in options]
c_args = [${ARCH_FLAGS}]
cpp_args = [${ARCH_FLAGS}]
c_link_args = ['--sysroot=${SYSROOT}', '-Wl,-rpath-link,${SYSROOT}/usr/lib:${SYSROOT}/lib']
cpp_link_args = ['--sysroot=${SYSROOT}', '-Wl,-rpath-link,${SYSROOT}/usr/lib:${SYSROOT}/lib']

[properties]
sys_root = '${SYSROOT}'

[host_machine]
system = 'linux'
cpu_family = 'arm'
cpu = 'cortex-a7'
endian = 'little'
EOF

# --- 4. Cross-compile static FreeType 2.13.3 ---
echo "[r3-sdk] Building static libfreetype.a..."
tar -xf "${DL_DIR}/freetype_2.13.3+dfsg.orig.tar.xz" -C "${SRC_DIR}"
FT_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'freetype-*' | head -n 1)"
meson setup "${SRC_DIR}/build-freetype" "${FT_SRC}" \
    --cross-file "${SRC_DIR}/r3-cross.meson" \
    --prefix="${DEPS_DIR}" \
    --libdir=lib \
    -Ddefault_library=static \
    -Dbuildtype=release \
    -Dzlib=system \
    -Dpng=enabled \
    -Dharfbuzz=disabled \
    -Dbzip2=disabled \
    -Dbrotli=disabled \
    -Dtests=disabled >/dev/null
ninja -C "${SRC_DIR}/build-freetype" install >/dev/null

# --- 5. Cross-compile static Pixman 0.42.2 ---
echo "[r3-sdk] Building static libpixman-1.a (ARMv7 SIMD + NEON)..."
tar -xf "${DL_DIR}/pixman_0.42.2.orig.tar.gz" -C "${SRC_DIR}"
PIX_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'pixman-*' | head -n 1)"
meson setup "${SRC_DIR}/build-pixman" "${PIX_SRC}" \
    --cross-file "${SRC_DIR}/r3-cross.meson" \
    --prefix="${DEPS_DIR}" \
    --libdir=lib \
    -Ddefault_library=static \
    -Dbuildtype=release \
    -Darm-simd=enabled \
    -Dneon=enabled \
    -Dgtk=disabled \
    -Dlibpng=disabled \
    -Dopenmp=disabled \
    -Dtests=disabled >/dev/null
ninja -C "${SRC_DIR}/build-pixman" install >/dev/null

# --- 6. Cross-compile static Cairo 1.18.4 (FreeType + PNG + Zlib, NO Fontconfig/X11/XCB) ---
echo "[r3-sdk] Building static libcairo.a (no fontconfig, no X11)..."
tar -xf "${DL_DIR}/cairo_1.18.4.orig.tar.xz" -C "${SRC_DIR}"
CAIRO_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'cairo-*' | head -n 1)"
meson setup "${SRC_DIR}/build-cairo" "${CAIRO_SRC}" \
    --cross-file "${SRC_DIR}/r3-cross.meson" \
    --prefix="${DEPS_DIR}" \
    --libdir=lib \
    -Ddefault_library=static \
    -Dbuildtype=release \
    -Dfreetype=enabled \
    -Dfontconfig=disabled \
    -Dpng=enabled \
    -Dzlib=enabled \
    -Dxlib=disabled \
    -Dxcb=disabled \
    -Dxlib-xcb=disabled \
    -Dtee=disabled \
    -Dglib=disabled \
    -Dlzo=disabled \
    -Dspectre=disabled \
    -Dsymbol-lookup=disabled \
    -Dtests=disabled \
    -Dgtk_doc=false >/dev/null
ninja -C "${SRC_DIR}/build-cairo" install >/dev/null

rm -rf "${SRC_DIR}"
touch "${STAMP_FILE}"
echo "[r3-sdk] Complete! Static archives in ${DEPS_DIR}/lib:"
ls -lh "${DEPS_DIR}/lib/"*.a
