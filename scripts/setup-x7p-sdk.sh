#!/usr/bin/env bash
set -euo pipefail

# Reproducible Youdao X7 Pro (RK3562 Cortex-A53 AArch64, Buildroot glibc 2.36 / GLIBCXX 3.4.29)
# sysroot and static graphics dependency builder (FreeType + Pixman + Cairo, zero fontconfig/X11/Wayland).
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

SYSROOT="${X7P_SYSROOT:-${ROOT_DIR}/build/x7p-sysroot}"
DEPS_DIR="${X7P_DEPS_DIR:-${ROOT_DIR}/build/x7p-deps}"
BOOKWORM_SYSROOT="${BOOKWORM_SYSROOT:-${ROOT_DIR}/build/bookworm-sysroot}"
OTA_IMG="${X7P_OTA_IMG:-${ROOT_DIR}/../images_from_ota/YDPY02-OTA.img}"
SCRATCH_X7P_STOCK="${X7P_STOCK_CACHE:-${ROOT_DIR}/build/.x7p-stock-cache}"
ADB_SERIAL="${ADB_SERIAL:-}"

DL_DIR="${ROOT_DIR}/build/.dl"
SRC_DIR="${ROOT_DIR}/build/.x7p-src"
DEBIAN_MIRROR="${DEBIAN_MIRROR:-https://mirrors.tuna.tsinghua.edu.cn/debian/pool/main}"

CC="${CROSS_CC:-aarch64-linux-gnu-gcc}"
CXX="${CROSS_CXX:-aarch64-linux-gnu-g++}"
AR="${CROSS_AR:-aarch64-linux-gnu-ar}"
RANLIB="${CROSS_RANLIB:-aarch64-linux-gnu-ranlib}"
STRIP="${CROSS_STRIP:-aarch64-linux-gnu-strip}"
PKG_CONFIG_REAL="$(command -v pkg-config)"

STAMP_FILE="${DEPS_DIR}/.x7p_sdk_ready_v1"
if [ -f "${STAMP_FILE}" ] && \
   [ -f "${SYSROOT}/lib/libc.so.6" ] && \
   [ -f "${SYSROOT}/usr/lib/libstdc++.so.6" ] && \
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
    echo "[x7p-sdk] Already ready at ${SYSROOT} and ${DEPS_DIR}"
    exit 0
fi

# ---------------------------------------------------------------------------
# 1. Ensure base glibc 2.36 AArch64 C headers & CRT objects exist
# ---------------------------------------------------------------------------
if [ ! -f "${BOOKWORM_SYSROOT}/usr/lib/aarch64-linux-gnu/crt1.o" ]; then
    echo "[x7p-sdk] Bootstrapping Debian Bookworm (glibc 2.36) header sysroot..."
    "${ROOT_DIR}/scripts/setup-bookworm-sysroot.sh"
fi

mkdir -p "${DL_DIR}" "${SRC_DIR}" "${SCRATCH_X7P_STOCK}" "${DEPS_DIR}/include" "${DEPS_DIR}/lib/pkgconfig"

# ---------------------------------------------------------------------------
# 2. Extract X7P runtime shared libraries from OTA EROFS image, cache, or ADB
# ---------------------------------------------------------------------------
if [ ! -f "${SCRATCH_X7P_STOCK}/libc.so.6" ] && [ -f "${OTA_IMG}" ]; then
    echo "[x7p-sdk] Extracting X7P runtime libraries from ${OTA_IMG}..."
    python3 - "${OTA_IMG}" "${SCRATCH_X7P_STOCK}" << 'PYEOF'
import ctypes, os, struct, sys

img_path, out_dir = sys.argv[1], sys.argv[2]
lz4 = ctypes.CDLL("liblz4.so")
lz4.LZ4_decompress_safe_partial.argtypes = [
    ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_int
]
lz4.LZ4_decompress_safe_partial.restype = ctypes.c_int

class ErofsReader:
    def __init__(self, f, base):
        self.f = f
        self.base = base
        f.seek(base + 1024)
        sb = f.read(128)
        (
            self.magic, _, _, blkszbits, _, self.root_nid,
            _, _, _, _, self.meta_blkaddr, _
        ) = struct.unpack_from("<III BB H Q Q I I I I", sb, 0)
        if self.magic != 0xE0F5E1E2:
            raise ValueError(f"Not EROFS at 0x{base:x}")
        self.fincompat = struct.unpack_from("<I", sb, 0x50)[0]
        self.BLKSZ = 1 << blkszbits

    def read_inode(self, nid):
        off = self.meta_blkaddr * self.BLKSZ + nid * 32
        self.f.seek(self.base + off)
        ibuf = self.f.read(64)
        i_format, i_xattr_icount, i_mode = struct.unpack_from("<HHH", ibuf, 0)
        ver = i_format & 1
        datalayout = (i_format >> 1) & 7
        if ver == 0:
            _, i_size, _, raw_blk, _ = struct.unpack_from("<HIIII", ibuf, 6)
            hdr_sz = 32
        else:
            i_size, raw_blk, _ = struct.unpack_from("<QII", ibuf, 8)
            hdr_sz = 64
        xattr_sz = (12 + 4 * (i_xattr_icount - 1)) if i_xattr_icount else 0
        return {
            "nid": nid, "layout": datalayout, "mode": i_mode,
            "size": i_size, "u": raw_blk, "data_off": off + hdr_sz + xattr_sz,
            "iloc": off, "isize": hdr_sz, "xsize": xattr_sz
        }

    @staticmethod
    def decode_bits(lobits, lomask, buf, bitpos):
        val = struct.unpack_from("<I", buf, bitpos // 8)[0] >> (bitpos & 7)
        return val & lomask, (val >> lobits) & 3

    def load_cluster(self, ebase, h_advise, lclusterbits, totalidx, lcn):
        lomask = (1 << lclusterbits) - 1
        big_pcluster = bool(h_advise & 2)
        comp4 = (32 - ebase % 32) // 4
        if comp4 == 8:
            comp4 = 0
        comp2 = ((totalidx - comp4) // 16) * 16 if ((h_advise & 1) and comp4 < totalidx) else 0
        rem, pos = lcn, ebase
        if rem < comp4:
            ashift = 2
        else:
            pos += comp4 * 4
            rem -= comp4
            if rem < comp2:
                ashift = 1
            else:
                pos += comp2 * 2
                rem -= comp2
                ashift = 2
        pos += rem * (1 << ashift)
        vcnt = 2 if (1 << ashift) == 4 else 16
        pack_sz = vcnt << ashift
        base = (pos // pack_sz) * pack_sz
        self.f.seek(self.base + base)
        inbuf = self.f.read(pack_sz + 4)
        idx = (pos - base) >> ashift
        encodebits = (pack_sz - 4) * 8 // vcnt
        lo, typ = self.decode_bits(lclusterbits, lomask, inbuf, encodebits * idx)
        if typ == 2:
            cblks = (lo & ~0x800) if (lo & 0x800) else 0
            return typ, 1 << lclusterbits, 1, 0, cblks
        nblk = 0 if big_pcluster else 1
        j = idx
        while j > 0:
            j -= 1
            lo_j, typ_j = self.decode_bits(lclusterbits, lomask, inbuf, encodebits * j)
            if big_pcluster:
                if typ_j == 2:
                    if lo_j & 0x800:
                        j -= 1
                        nblk += (lo_j & ~0x800)
                    else:
                        j -= (lo_j - 2)
                else:
                    nblk += 1
            else:
                if typ_j == 2:
                    j -= lo_j
                if j >= 0:
                    nblk += 1
        base_blk = struct.unpack_from("<I", inbuf, pack_sz - 4)[0]
        return typ, lo, 0, base_blk + nblk, 1

    def read_file(self, ino):
        sz = ino["size"]
        if sz == 0:
            return b""
        layout = ino["layout"]
        if layout == 0:
            self.f.seek(self.base + ino["u"] * self.BLKSZ)
            return self.f.read(sz)
        if layout == 2:
            out = bytearray()
            nblks, rem = sz // self.BLKSZ, sz % self.BLKSZ
            if nblks > 0 and ino["u"] != 0xffffffff:
                self.f.seek(self.base + ino["u"] * self.BLKSZ)
                out.extend(self.f.read(nblks * self.BLKSZ))
            if rem > 0:
                self.f.seek(self.base + ino["data_off"])
                out.extend(self.f.read(rem))
            return bytes(out)
        if layout == 3:
            mh_off = ((ino["iloc"] + ino["isize"] + ino["xsize"] + 7) // 8) * 8
            self.f.seek(self.base + mh_off)
            h_frag, h_advise, _, h_cbits = struct.unpack("<IHBB", self.f.read(8))
            idata_size = (h_frag >> 16) & 0xffff
            lclusterbits = 12 + (h_cbits & 7)
            LCSZ = 1 << lclusterbits
            ebase = mh_off + 8
            totalidx = (sz + LCSZ - 1) >> lclusterbits
            clusters = [self.load_cluster(ebase, h_advise, lclusterbits, totalidx, l) for l in range(totalidx)]
            comp4 = (32 - ebase % 32) // 4
            if comp4 == 8:
                comp4 = 0
            comp2 = ((totalidx - comp4) // 16) * 16 if ((h_advise & 1) and comp4 < totalidx) else 0
            rem_tail = totalidx - comp4 - comp2
            idata_off = ebase + comp4 * 4 + comp2 * 2 + (((rem_tail + 1) // 2) * 8 if rem_tail > 0 else 0)
            heads = []
            for l in range(totalidx):
                typ, cofs, _, pblk, _ = clusters[l]
                if typ in (0, 1, 3):
                    cblks = clusters[l + 1][4] if ((h_advise & 2) and l + 1 < totalidx and clusters[l + 1][0] == 2 and clusters[l + 1][4] > 0) else 1
                    heads.append(((l << lclusterbits) | cofs, typ, pblk, cblks))
            heads.append((sz, -1, 0, 0))
            out = bytearray(sz)
            zero_pad = bool(self.fincompat & 1)
            for hi in range(len(heads) - 1):
                la, typ, pblk, cblks = heads[hi]
                olen = min(sz, heads[hi + 1][0]) - la
                if olen <= 0:
                    continue
                is_inline = (hi == len(heads) - 2) and bool(h_advise & 8) and idata_size > 0
                if is_inline:
                    self.f.seek(self.base + idata_off)
                    raw = self.f.read(idata_size)
                else:
                    self.f.seek(self.base + pblk * self.BLKSZ)
                    raw = self.f.read(cblks * self.BLKSZ)
                if typ == 0:
                    pofs = la & (self.BLKSZ - 1)
                    if (h_advise & 0x10) and not is_inline:
                        right = min(olen, self.BLKSZ - pofs)
                        out[la:la + right] = raw[pofs:pofs + right]
                        if olen > right:
                            out[la + right:la + olen] = raw[:olen - right]
                    else:
                        out[la:la + olen] = raw[:olen]
                else:
                    if zero_pad and not is_inline:
                        nz = 0
                        while nz < min(len(raw), self.BLKSZ) and raw[nz] == 0:
                            nz += 1
                        raw = raw[nz:]
                    dst = ctypes.create_string_buffer(olen)
                    ret = lz4.LZ4_decompress_safe_partial(raw, dst, len(raw), olen, olen)
                    if ret < 0:
                        raise RuntimeError(f"LZ4 failed ret={ret}")
                    out[la:la + ret] = dst.raw[:ret]
            return bytes(out)
        raise RuntimeError(f"Unsupported layout {layout}")

    def list_dir(self, nid):
        data = self.read_file(self.read_inode(nid))
        entries, pos = [], 0
        while pos < len(data):
            blk = data[pos:pos + self.BLKSZ]
            if len(blk) < 12:
                break
            _, first_nameoff = struct.unpack_from("<QH", blk, 0)
            nd = first_nameoff // 12
            for i in range(nd):
                dnid, nameoff, ftype, _ = struct.unpack_from("<QHBB", blk, i * 12)
                endoff = struct.unpack_from("<H", blk, (i + 1) * 12 + 8)[0] if i + 1 < nd else len(blk)
                name = blk[nameoff:endoff].split(b"\x00")[0].decode("utf-8", "replace")
                entries.append((name, dnid, ftype))
            pos += self.BLKSZ
        return entries

    def lookup(self, path, depth=0):
        if depth > 8:
            return None
        cur = self.root_nid
        parts = [p for p in path.split("/") if p]
        for idx, p in enumerate(parts):
            found = None
            for name, dnid, ftype in self.list_dir(cur):
                if name == p:
                    found = (dnid, ftype)
                    break
            if not found:
                return None
            dnid, ftype = found
            ino = self.read_inode(dnid)
            if ftype == 7 or (ino["mode"] & 0o170000) == 0o120000:
                target = self.read_file(ino).decode("utf-8", "replace")
                prefix = "/" + "/".join(parts[:idx]) if idx > 0 else ""
                full = target if target.startswith("/") else prefix + "/" + target
                norm = []
                for seg in full.split("/"):
                    if not seg or seg == ".":
                        continue
                    if seg == "..":
                        if norm:
                            norm.pop()
                    else:
                        norm.append(seg)
                rest = parts[idx + 1:]
                return self.lookup("/" + "/".join(norm + rest), depth + 1)
            cur = dnid
        return self.read_inode(cur)

with open(img_path, "rb") as f:
    # Locate EROFS magic (0xE0F5E1E2 at base + 1024) inside RKFW/RKAF OTA image
    erofs_base = None
    data_mm = f.read(64 * 1024 * 1024)
    magic_bytes = struct.pack("<I", 0xE0F5E1E2)
    pos = 0
    while True:
        idx = data_mm.find(magic_bytes, pos)
        if idx < 0:
            break
        if idx >= 1024:
            cand = idx - 1024
            try:
                r_test = ErofsReader(f, cand)
                if r_test.lookup("/usr/lib/libc.so.6") is not None:
                    erofs_base = cand
                    break
            except Exception:
                pass
        pos = idx + 4
    if erofs_base is None:
        raise RuntimeError("Could not locate rootfs EROFS in OTA image")
    r = ErofsReader(f, erofs_base)
    libs = [
        "ld-linux-aarch64.so.1", "libc.so.6", "libm.so.6", "libdl.so.2",
        "libpthread.so.0", "librt.so.1", "libgcc_s.so.1", "libatomic.so.1.2.0",
        "libstdc++.so.6.0.29", "libdrm.so.2.4.0", "libts.so.0.10.4",
        "libfreetype.so.6.17.4", "libpng16.so.16.37.0", "libjpeg.so.8.2.2",
        "libz.so.1.2.11", "libcurl.so.4.7.0",
    ]
    for lib in libs:
        ino = r.lookup(f"/usr/lib/{lib}") or r.lookup(f"/lib/{lib}")
        if ino is None:
            raise RuntimeError(f"Missing {lib} in X7P EROFS image")
        out_file = os.path.join(out_dir, lib)
        with open(out_file, "wb") as wf:
            wf.write(r.read_file(ino))
        os.chmod(out_file, 0o755)
    print(f"[x7p-sdk] Extracted {len(libs)} libraries from EROFS@0x{erofs_base:x}")
PYEOF
fi

fetch_x7p_lib() {
    local remote_path="$1"
    local local_dest="$2"
    local base_name
    base_name="$(basename "${remote_path}")"
    local cache_file="${SCRATCH_X7P_STOCK}/${base_name}"
    if [ -s "${cache_file}" ]; then
        cp -f "${cache_file}" "${local_dest}"
        return 0
    fi
    local adb_cmd=(adb)
    if [ -n "${ADB_SERIAL}" ]; then
        adb_cmd=(adb -s "${ADB_SERIAL}")
    fi
    if command -v adb >/dev/null 2>&1 && "${adb_cmd[@]}" get-state >/dev/null 2>&1; then
        "${adb_cmd[@]}" pull "${remote_path}" "${local_dest}" >/dev/null
        cp -f "${local_dest}" "${cache_file}"
        return 0
    fi
    echo "[x7p-sdk] ERROR: Missing ${remote_path} (no OTA image at '${OTA_IMG}', cache '${cache_file}', or ADB device)" >&2
    return 1
}

echo "[x7p-sdk] Assembling X7P sysroot at ${SYSROOT}..."
rm -rf "${SYSROOT}"
mkdir -p "${SYSROOT}/lib" "${SYSROOT}/usr/lib" "${SYSROOT}/usr/include"

# Copy clean glibc 2.36 & Linux UAPI headers from bookworm-sysroot (excluding library headers staged in DEPS_DIR)
cp -a "${BOOKWORM_SYSROOT}/usr/include/aarch64-linux-gnu" "${SYSROOT}/usr/include/"
for hdr_item in "${BOOKWORM_SYSROOT}/usr/include/"*; do
    hname="$(basename "${hdr_item}")"
    case "${hname}" in
        aarch64-linux-gnu|cairo|freetype2|libpng*|drm|libdrm|wayland*|EGL|GLES*|KHR|jpeglib.h|jconfig.h|jmorecfg.h|jerror.h|png.h|pngconf.h|pnglibconf.h|zlib.h|zconf.h|xf86drm*.h|tslib.h)
            continue
            ;;
        *)
            cp -a "${hdr_item}" "${SYSROOT}/usr/include/"
            ;;
    esac
done

# Copy CRT startup objects and libc_nonshared.a
for crt in crt1.o crti.o crtn.o Scrt1.o gcrt1.o libc_nonshared.a; do
    if [ -f "${BOOKWORM_SYSROOT}/usr/lib/aarch64-linux-gnu/${crt}" ]; then
        cp -f "${BOOKWORM_SYSROOT}/usr/lib/aarch64-linux-gnu/${crt}" "${SYSROOT}/usr/lib/${crt}"
    fi
done

# Populate X7P exact device shared libraries
fetch_x7p_lib "/usr/lib/ld-linux-aarch64.so.1" "${SYSROOT}/lib/ld-linux-aarch64.so.1"
ln -sfn ../../lib/ld-linux-aarch64.so.1 "${SYSROOT}/usr/lib/ld-linux-aarch64.so.1"

for core_so in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libgcc_s.so.1; do
    fetch_x7p_lib "/usr/lib/${core_so}" "${SYSROOT}/lib/${core_so}"
    ln -sfn "../../lib/${core_so}" "${SYSROOT}/usr/lib/${core_so}"
done
ln -sfn libm.so.6 "${SYSROOT}/usr/lib/libm.so"
ln -sfn libdl.so.2 "${SYSROOT}/usr/lib/libdl.so"
ln -sfn libpthread.so.0 "${SYSROOT}/usr/lib/libpthread.so"
ln -sfn librt.so.1 "${SYSROOT}/usr/lib/librt.so"
ln -sfn libgcc_s.so.1 "${SYSROOT}/usr/lib/libgcc_s.so"

cat > "${SYSROOT}/usr/lib/libc.so" << 'EOF'
OUTPUT_FORMAT(elf64-littleaarch64)
GROUP ( libc.so.6 libc_nonshared.a AS_NEEDED ( ld-linux-aarch64.so.1 ) )
EOF

fetch_x7p_lib "/usr/lib/libatomic.so.1.2.0" "${SYSROOT}/usr/lib/libatomic.so.1.2.0"
ln -sfn libatomic.so.1.2.0 "${SYSROOT}/usr/lib/libatomic.so.1"
ln -sfn libatomic.so.1 "${SYSROOT}/usr/lib/libatomic.so"

fetch_x7p_lib "/usr/lib/libstdc++.so.6.0.29" "${SYSROOT}/usr/lib/libstdc++.so.6.0.29"
ln -sfn libstdc++.so.6.0.29 "${SYSROOT}/usr/lib/libstdc++.so.6"
ln -sfn libstdc++.so.6 "${SYSROOT}/usr/lib/libstdc++.so"

fetch_x7p_lib "/usr/lib/libdrm.so.2.4.0" "${SYSROOT}/usr/lib/libdrm.so.2.4.0"
ln -sfn libdrm.so.2.4.0 "${SYSROOT}/usr/lib/libdrm.so.2"
ln -sfn libdrm.so.2 "${SYSROOT}/usr/lib/libdrm.so"

fetch_x7p_lib "/usr/lib/libts.so.0.10.4" "${SYSROOT}/usr/lib/libts.so.0.10.4"
ln -sfn libts.so.0.10.4 "${SYSROOT}/usr/lib/libts.so.0"
ln -sfn libts.so.0 "${SYSROOT}/usr/lib/libts.so"

fetch_x7p_lib "/usr/lib/libfreetype.so.6.17.4" "${SYSROOT}/usr/lib/libfreetype.so.6.17.4"
ln -sfn libfreetype.so.6.17.4 "${SYSROOT}/usr/lib/libfreetype.so.6"
ln -sfn libfreetype.so.6 "${SYSROOT}/usr/lib/libfreetype.so"

fetch_x7p_lib "/usr/lib/libpng16.so.16.37.0" "${SYSROOT}/usr/lib/libpng16.so.16.37.0"
ln -sfn libpng16.so.16.37.0 "${SYSROOT}/usr/lib/libpng16.so.16"
ln -sfn libpng16.so.16 "${SYSROOT}/usr/lib/libpng16.so"
ln -sfn libpng16.so "${SYSROOT}/usr/lib/libpng.so"

fetch_x7p_lib "/usr/lib/libjpeg.so.8.2.2" "${SYSROOT}/usr/lib/libjpeg.so.8.2.2"
ln -sfn libjpeg.so.8.2.2 "${SYSROOT}/usr/lib/libjpeg.so.8"
ln -sfn libjpeg.so.8 "${SYSROOT}/usr/lib/libjpeg.so"

fetch_x7p_lib "/usr/lib/libz.so.1.2.11" "${SYSROOT}/usr/lib/libz.so.1.2.11"
ln -sfn libz.so.1.2.11 "${SYSROOT}/usr/lib/libz.so.1"
ln -sfn libz.so.1 "${SYSROOT}/usr/lib/libz.so"

fetch_x7p_lib "/usr/lib/libcurl.so.4.7.0" "${SYSROOT}/usr/lib/libcurl.so.4.7.0"
ln -sfn libcurl.so.4.7.0 "${SYSROOT}/usr/lib/libcurl.so.4"
ln -sfn libcurl.so.4 "${SYSROOT}/usr/lib/libcurl.so"

# ---------------------------------------------------------------------------
# 3. Download upstream tarballs & stage headers / static libraries in DEPS_DIR
# ---------------------------------------------------------------------------
dl_pkg() {
    local subpath="$1"
    local filename
    filename="$(basename "${subpath}")"
    local local_name="${filename//%2B/+}"
    if [ ! -s "${DL_DIR}/${local_name}" ]; then
        echo "[x7p-sdk] Downloading ${local_name}..."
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

GCC_INC_DIR="$("${CC}" -print-file-name=include)"
SYS_CFLAGS="-nostdinc -isystem ${GCC_INC_DIR} -isystem ${SYSROOT}/usr/include/aarch64-linux-gnu -isystem ${SYSROOT}/usr/include"
SYS_LDFLAGS="-B${SYSROOT}/usr/lib -L${SYSROOT}/usr/lib -L${SYSROOT}/lib -Wl,-rpath-link,${SYSROOT}/usr/lib:${SYSROOT}/lib"

# --- zlib headers + pkg-config (links against X7P libz.so.1) ---
tar -xf "${DL_DIR}/zlib_1.2.11.dfsg.orig.tar.gz" -C "${SRC_DIR}"
ZLIB_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'zlib-*' | head -n 1)"
cp -f "${ZLIB_SRC}/zlib.h" "${ZLIB_SRC}/zconf.h" "${DEPS_DIR}/include/"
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

# --- libpng16 headers + pkg-config (links against X7P libpng16.so.16) ---
tar -xf "${DL_DIR}/libpng1.6_1.6.37.orig.tar.gz" -C "${SRC_DIR}"
PNG_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'libpng*' | head -n 1)"
mkdir -p "${DEPS_DIR}/include/libpng16"
cp -f "${PNG_SRC}/png.h" "${PNG_SRC}/pngconf.h" "${DEPS_DIR}/include/libpng16/"
cp -f "${PNG_SRC}/scripts/pnglibconf.h.prebuilt" "${DEPS_DIR}/include/libpng16/pnglibconf.h"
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

# --- libjpeg-turbo headers (-DWITH_JPEG8=ON -> JPEG_LIB_VERSION == 80, sizeof(jpeg_decompress_struct) == 656) ---
tar -xf "${DL_DIR}/libjpeg-turbo_2.1.5.orig.tar.gz" -C "${SRC_DIR}"
JPEG_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'libjpeg-turbo-*' | head -n 1)"
cmake -S "${JPEG_SRC}" -B "${SRC_DIR}/build-jpeg" \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_C_COMPILER="${CC}" \
    -DCMAKE_C_FLAGS="${SYS_CFLAGS}" \
    -DCMAKE_EXE_LINKER_FLAGS="${SYS_LDFLAGS}" \
    -DCMAKE_INSTALL_PREFIX="${DEPS_DIR}" \
    -DWITH_JPEG8=ON \
    -DENABLE_SHARED=OFF \
    -DENABLE_STATIC=ON \
    -DWITH_TURBOJPEG=OFF \
    -DWITH_SIMD=OFF >/dev/null
cp -f "${JPEG_SRC}/jpeglib.h" "${JPEG_SRC}/jmorecfg.h" "${JPEG_SRC}/jerror.h" \
      "${SRC_DIR}/build-jpeg/jconfig.h" "${DEPS_DIR}/include/"

cat > "${SRC_DIR}/chk_jpeg_abi.c" << 'EOF'
#include <stdio.h>
#include <jpeglib.h>
_Static_assert(JPEG_LIB_VERSION == 80, "Expected JPEG_LIB_VERSION == 80 for X7P libjpeg.so.8");
_Static_assert(sizeof(struct jpeg_decompress_struct) == 656, "Expected 64-bit jpeg_decompress_struct == 656 bytes");
int main(void) { return 0; }
EOF
"${CC}" ${SYS_CFLAGS} -I"${DEPS_DIR}/include" -c "${SRC_DIR}/chk_jpeg_abi.c" -o "${SRC_DIR}/chk_jpeg_abi.o"
echo "[x7p-sdk] Verified X7P libjpeg.so.8 header ABI (JPEG_LIB_VERSION=80, sizeof=656)."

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
cat > "${SRC_DIR}/pkg-config-x7p.sh" << EOF
#!/usr/bin/env bash
export PKG_CONFIG_SYSROOT_DIR=""
export PKG_CONFIG_LIBDIR="${DEPS_DIR}/lib/pkgconfig"
export PKG_CONFIG_PATH="${DEPS_DIR}/lib/pkgconfig"
exec "${PKG_CONFIG_REAL}" "\$@"
EOF
chmod +x "${SRC_DIR}/pkg-config-x7p.sh"

cat > "${SRC_DIR}/x7p-cross.meson" << EOF
[binaries]
c = '${CC}'
cpp = '${CXX}'
ar = '${AR}'
strip = '${STRIP}'
pkg-config = '${SRC_DIR}/pkg-config-x7p.sh'

[built-in options]
c_args = ['-O2', '-fPIC', '-fvisibility=hidden', '-ffunction-sections', '-fdata-sections', '-mcpu=cortex-a53', '-mno-outline-atomics', '-nostdinc', '-iwithprefix', 'include', '-iwithprefix', 'include-fixed', '-isystem${DEPS_DIR}/include', '-isystem${SYSROOT}/usr/include/aarch64-linux-gnu', '-isystem${SYSROOT}/usr/include']
cpp_args = ['-O2', '-fPIC', '-fvisibility=hidden', '-ffunction-sections', '-fdata-sections', '-mcpu=cortex-a53', '-mno-outline-atomics']
c_link_args = ['-B${SYSROOT}/usr/lib', '-L${SYSROOT}/usr/lib', '-L${SYSROOT}/lib', '-Wl,-rpath-link,${SYSROOT}/usr/lib:${SYSROOT}/lib']
cpp_link_args = ['-B${SYSROOT}/usr/lib', '-L${SYSROOT}/usr/lib', '-L${SYSROOT}/lib', '-Wl,-rpath-link,${SYSROOT}/usr/lib:${SYSROOT}/lib']

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'cortex-a53'
endian = 'little'
EOF

# --- 4. Cross-compile static FreeType 2.13.3 ---
echo "[x7p-sdk] Building static libfreetype.a..."
tar -xf "${DL_DIR}/freetype_2.13.3+dfsg.orig.tar.xz" -C "${SRC_DIR}"
FT_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'freetype-*' | head -n 1)"
meson setup "${SRC_DIR}/build-freetype" "${FT_SRC}" \
    --cross-file "${SRC_DIR}/x7p-cross.meson" \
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

# --- 5. Cross-compile static Pixman 0.42.2 (AArch64 NEON) ---
echo "[x7p-sdk] Building static libpixman-1.a (AArch64 NEON)..."
tar -xf "${DL_DIR}/pixman_0.42.2.orig.tar.gz" -C "${SRC_DIR}"
PIX_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'pixman-*' | head -n 1)"
meson setup "${SRC_DIR}/build-pixman" "${PIX_SRC}" \
    --cross-file "${SRC_DIR}/x7p-cross.meson" \
    --prefix="${DEPS_DIR}" \
    --libdir=lib \
    -Ddefault_library=static \
    -Dbuildtype=release \
    -Da64-neon=enabled \
    -Dgtk=disabled \
    -Dlibpng=disabled \
    -Dopenmp=disabled \
    -Dtests=disabled >/dev/null
ninja -C "${SRC_DIR}/build-pixman" install >/dev/null

# --- 6. Cross-compile static Cairo 1.18.4 (FreeType + PNG + Zlib, NO Fontconfig/X11/XCB) ---
echo "[x7p-sdk] Building static libcairo.a (no fontconfig, no X11)..."
tar -xf "${DL_DIR}/cairo_1.18.4.orig.tar.xz" -C "${SRC_DIR}"
CAIRO_SRC="$(find "${SRC_DIR}" -maxdepth 1 -type d -name 'cairo-*' | head -n 1)"
meson setup "${SRC_DIR}/build-cairo" "${CAIRO_SRC}" \
    --cross-file "${SRC_DIR}/x7p-cross.meson" \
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
echo "[x7p-sdk] Complete! Static archives in ${DEPS_DIR}/lib:"
ls -lh "${DEPS_DIR}/lib/"*.a
