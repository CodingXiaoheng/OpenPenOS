#!/usr/bin/env bash
set -euo pipefail

# Reproducible rootless Debian Bookworm arm64 minbase builder for /userdisk/.openpenos_root
if [ "$(id -u)" -ne 0 ]; then
    exec unshare -Urm --map-auto "$0" "$@"
fi

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BOARD="${BOARD:-youdao-x3s}"
OUT_TAR="${ROOT_DIR}/out/openpenos-debian-bookworm-arm64.tar.gz"
STAGE_DIR="${ROOT_DIR}/build/debian-rootfs"
DEBIAN_MIRROR="${DEBIAN_MIRROR:-http://mirrors.ustc.edu.cn/debian}"
FALLBACK_MIRROR="http://deb.debian.org/debian"

STAGE_CACHE="/home/xiaoheng/Documents/youdao/RK_MTP_DebugTool/.build_cache/initramfs_stage"
ADBD_BIN="${ADBD_BIN:-${STAGE_CACHE}/usr/bin/adbd}"
LIBCRYPTO11="${LIBCRYPTO11:-${STAGE_CACHE}/lib64/libcrypto.so.1.1}"
LIBATOMIC1="${LIBATOMIC1:-${STAGE_CACHE}/lib64/libatomic.so.1}"

mkdir -p "$(dirname "${OUT_TAR}")" "${STAGE_DIR}"

cleanup_mounts() {
    for mp in "${STAGE_DIR}/dev/pts" "${STAGE_DIR}/dev/shm" "${STAGE_DIR}/dev/null" \
              "${STAGE_DIR}/dev/zero" "${STAGE_DIR}/dev/full" "${STAGE_DIR}/dev/random" \
              "${STAGE_DIR}/dev/urandom" "${STAGE_DIR}/dev/tty" "${STAGE_DIR}/dev" \
              "${STAGE_DIR}/proc" "${STAGE_DIR}/sys"; do
        umount -lf "${mp}" 2>/dev/null || true
    done
}
trap cleanup_mounts EXIT

PKGS="systemd,systemd-sysv,systemd-timesyncd,udev,dbus,kmod,procps,iproute2,iputils-ping,openssh-server,alsa-utils,ffmpeg,gstreamer1.0-plugins-base,gstreamer1.0-plugins-good,gstreamer1.0-alsa,gstreamer1.0-libav,glib-networking,i2c-tools,evtest,v4l-utils,libdrm-tests,iw,wpasupplicant,wireless-regdb,bluez,rfkill,less,nano,ca-certificates,curl,weston,seatd,libseat1,libgl1-mesa-dri,libegl-mesa0,libgles2-mesa,mesa-utils-bin,libcairo2,libpangocairo-1.0-0,libpng16-16,libjpeg62-turbo,libwebp7,libcurl4,libsqlite3-0,libopencv-video406,libopencv-calib3d406,libopencv-features2d406,libopencv-imgproc406,libopencv-core406,fonts-wqy-microhei"

if [ ! -x "${STAGE_DIR}/bin/bash" ]; then
    rm -rf "${STAGE_DIR}"
    mkdir -p "${STAGE_DIR}"
    echo "[rootfs] Bootstrapping Debian bookworm arm64 minbase..."
    if ! debootstrap --arch=arm64 --variant=minbase --include="${PKGS}" bookworm "${STAGE_DIR}" "${DEBIAN_MIRROR}"; then
        echo "[rootfs] Primary mirror failed; retrying with ${FALLBACK_MIRROR}..."
        cleanup_mounts
        rm -rf "${STAGE_DIR}"
        mkdir -p "${STAGE_DIR}"
        debootstrap --arch=arm64 --variant=minbase --include="${PKGS}" bookworm "${STAGE_DIR}" "${FALLBACK_MIRROR}"
    fi
fi

cleanup_mounts

echo "[rootfs] Applying OpenPenOS embedded configurations..."
echo "openpenos" > "${STAGE_DIR}/etc/hostname"
ln -sfn ../usr/share/zoneinfo/Asia/Shanghai "${STAGE_DIR}/etc/localtime"
echo "Asia/Shanghai" > "${STAGE_DIR}/etc/timezone"
cat > "${STAGE_DIR}/etc/adjtime" << 'EOF'
0.0 0 0.0
0
LOCAL
EOF
cat > "${STAGE_DIR}/etc/hosts" << 'EOF'
127.0.0.1 localhost openpenos
::1       localhost ip6-localhost ip6-loopback
EOF

# Set root password to 'openpenos' for SSH / serial console login
PASS_HASH="$(openssl passwd -6 openpenos)"
sed -i "s|^root:[^:]*:|root:${PASS_HASH}:|" "${STAGE_DIR}/etc/shadow"
sed -i 's/^#\?PermitRootLogin.*/PermitRootLogin yes/' "${STAGE_DIR}/etc/ssh/sshd_config" 2>/dev/null || true

# Copy built kernel modules into usr/lib/modules (preserving usrmerge /lib -> usr/lib symlink)
if [ -d "${ROOT_DIR}/out/${BOARD}/modules/lib/modules" ]; then
    mkdir -p "${STAGE_DIR}/usr/lib/modules"
    cp -a "${ROOT_DIR}/out/${BOARD}/modules/lib/modules/"* "${STAGE_DIR}/usr/lib/modules/"
fi

# 1. Hardware Watchdog seamless takeover by systemd PID 1 (prevents 25s U-Boot WDT reset)
mkdir -p "${STAGE_DIR}/etc/systemd/system.conf.d"
cat > "${STAGE_DIR}/etc/systemd/system.conf.d/10-openpenos-watchdog.conf" << 'EOF'
[Manager]
RuntimeWatchdogSec=10s
RebootWatchdogSec=25s
DefaultTimeoutStopSec=10s
EOF

# 2. Volatile journald & tmpfs runtime dirs (protects eMMC flash wear & power-cut safety)
mkdir -p "${STAGE_DIR}/etc/systemd/journald.conf.d"
cat > "${STAGE_DIR}/etc/systemd/journald.conf.d/10-volatile.conf" << 'EOF'
[Journal]
Storage=volatile
RuntimeMaxUse=8M
EOF

cat > "${STAGE_DIR}/etc/fstab" << 'EOF'
tmpfs /tmp     tmpfs nosuid,nodev,size=128M 0 0
tmpfs /var/log tmpfs nosuid,nodev,size=16M  0 0
EOF

# 3. Bundle unauthenticated root adbd + OpenSSL 1.1 & libatomic runtime
mkdir -p "${STAGE_DIR}/opt/openpenos/adbd" "${STAGE_DIR}/usr/local/sbin" "${STAGE_DIR}/mnt/userdisk"
cp -f "${ADBD_BIN}" "${STAGE_DIR}/opt/openpenos/adbd/adbd"
cp -f "${LIBCRYPTO11}" "${STAGE_DIR}/opt/openpenos/adbd/libcrypto.so.1.1"
cp -f "${LIBATOMIC1}" "${STAGE_DIR}/opt/openpenos/adbd/libatomic.so.1"
chmod 0755 "${STAGE_DIR}/opt/openpenos/adbd/adbd"

cat > "${STAGE_DIR}/usr/local/sbin/openpenos-usb-gadget.sh" << 'EOF'
#!/bin/sh
set -u

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

WAKE=0
RUNNING=1
SLEEP_PID=""

trap 'WAKE=1' USR1
trap 'RUNNING=0; [ -n "${SLEEP_PID}" ] && kill "${SLEEP_PID}" 2>/dev/null || true' TERM INT

log_kmsg() {
    echo "<6>[openpenos-usb] $*" > /dev/kmsg 2>/dev/null || true
    echo "[openpenos-usb] $*" > /dev/pmsg0 2>/dev/null || true
}

SERIAL="2BB0600001918269"
if grep -q "androidboot.serialno=" /proc/cmdline 2>/dev/null; then
    SERIAL="$(sed -n 's/.*androidboot.serialno=\([^ ]*\).*/\1/p' /proc/cmdline)"
fi

mountpoint -q /sys/kernel/config 2>/dev/null || mount -t configfs none /sys/kernel/config 2>/dev/null || true
mountpoint -q /sys/kernel/debug 2>/dev/null || mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null || true

G="/sys/kernel/config/usb_gadget/rockchip"

if [ ! -d "${G}" ]; then
    mkdir -p "${G}" "${G}/strings/0x409" "${G}/configs/b.1/strings/0x409" "${G}/functions/ffs.adb"
    echo 0x2207 > "${G}/idVendor"
    echo 0x0011 > "${G}/idProduct"
    echo 0x0310 > "${G}/bcdDevice"
    echo 0x0200 > "${G}/bcdUSB"
    echo "OpenPenOS" > "${G}/strings/0x409/manufacturer"
    echo "OpenPenOS-X3S-Debian-Rescue" > "${G}/strings/0x409/product"
    echo "${SERIAL}" > "${G}/strings/0x409/serialnumber"
    echo 500 > "${G}/configs/b.1/MaxPower"
    echo "adb" > "${G}/configs/b.1/strings/0x409/configuration"

    # Microsoft OS Descriptors for driverless WinUSB binding on Windows
    echo 0x1 > "${G}/os_desc/b_vendor_code" 2>/dev/null || true
    echo "MSFT100" > "${G}/os_desc/qw_sign" 2>/dev/null || true
    echo 1 > "${G}/os_desc/use" 2>/dev/null || true
    ln -sf "${G}/configs/b.1" "${G}/os_desc/b.1" 2>/dev/null || true

    ln -sf "${G}/functions/ffs.adb" "${G}/configs/b.1/ffs.adb"
fi

mkdir -p /dev/usb-ffs/adb
mountpoint -q /dev/usb-ffs/adb 2>/dev/null || mount -t functionfs adb /dev/usb-ffs/adb

ADBD_PID=""
ensure_adbd() {
    if [ -n "${ADBD_PID}" ] && kill -0 "${ADBD_PID}" 2>/dev/null; then
        return 0
    fi
    EXISTING_PID="$(pgrep -x adbd 2>/dev/null | head -n 1 || true)"
    if [ -n "${EXISTING_PID}" ]; then
        ADBD_PID="${EXISTING_PID}"
        return 0
    fi
    LD_LIBRARY_PATH=/opt/openpenos/adbd /opt/openpenos/adbd/adbd >/tmp/adbd.log 2>&1 &
    ADBD_PID="$!"
    log_kmsg "Started adbd (pid=${ADBD_PID})"
}

ffs_endpoints_ready() {
    [ -e /dev/usb-ffs/adb/ep1 ] || return 1
    for link in "${G}/configs/b.1/"*; do
        [ -L "${link}" ] || continue
        target="$(readlink "${link}" 2>/dev/null || true)"
        name="${target##*/}"
        case "${name}" in
            ffs.*)
                fn="${name#ffs.}"
                [ -e "/dev/usb-ffs/${fn}/ep1" ] || return 1
                ;;
        esac
    done
    return 0
}

find_udc() {
    ls /sys/class/udc 2>/dev/null | head -n 1 || true
}

bind_udc() {
    UDC=""
    for _ in $(seq 1 50); do
        UDC="$(find_udc)"
        [ -n "${UDC}" ] && break
        sleep 0.1
    done
    if [ -z "${UDC}" ]; then
        log_kmsg "ERROR: No UDC found in /sys/class/udc!"
        return 1
    fi

    for _ in $(seq 1 50); do
        ffs_endpoints_ready && break
        sleep 0.1
    done
    if ! ffs_endpoints_ready; then
        log_kmsg "WARN: FunctionFS endpoints not ready before UDC bind"
        return 1
    fi

    # Allow user-space daemon to finish opening ep1/ep2 after ep0 descriptor write
    sleep 0.15

    [ -w "/sys/bus/platform/devices/${UDC}/power/control" ] && \
        echo on > "/sys/bus/platform/devices/${UDC}/power/control" 2>/dev/null || true
    [ -w "/sys/kernel/debug/usb/${UDC}/mode" ] && \
        echo device > "/sys/kernel/debug/usb/${UDC}/mode" 2>/dev/null || true

    echo "" > "${G}/UDC" 2>/dev/null || true
    if ! echo "${UDC}" > "${G}/UDC" 2>/tmp/udc_bind.err; then
        echo 0 > "${G}/os_desc/use" 2>/dev/null || true
        rm -f "${G}/os_desc/b.1" 2>/dev/null || true
        if ! echo "${UDC}" > "${G}/UDC" 2>>/tmp/udc_bind.err; then
            log_kmsg "ERROR: Failed to bind gadget to UDC=${UDC}"
            return 1
        fi
    fi
    echo connect > "/sys/class/udc/${UDC}/soft_connect" 2>/dev/null || true
    log_kmsg "Bound gadget to UDC=${UDC} (adbd pid=${ADBD_PID:-none})"
    return 0
}

is_pc_host_attached() {
    for ext in /sys/class/extcon/*/state; do
        [ -r "${ext}" ] || continue
        if grep -Eq '(^|[[:space:]])(SDP|CDP)=1([[:space:]]|$)' "${ext}" 2>/dev/null; then
            return 0
        fi
    done
    return 1
}

ensure_adbd
bind_udc || true

# Write post-boot hardware verification report onto userdisk (never auto-reboot)
if [ -d /mnt/userdisk ]; then
    {
        echo "=== OpenPenOS Stage-1 Boot Report ($(date -Is 2>/dev/null || true)) ==="
        uname -a
        echo "--- UDC ---"
        ls -la /sys/class/udc 2>&1 || true
        echo "--- DRM ---"
        ls -la /sys/class/drm /dev/dri 2>&1 || true
        echo "--- INPUT ---"
        cat /proc/bus/input/devices 2>&1 || true
        echo "--- ALSA ---"
        cat /proc/asound/cards 2>&1 || true
        echo "--- LEDS & BACKLIGHT ---"
        ls -la /sys/class/leds /sys/class/backlight 2>&1 || true
        echo "--- V4L2 ---"
        ls -la /dev/video* /dev/media* /dev/v4l-subdev* 2>&1 || true
        echo "--- DMESG TAIL ---"
        dmesg | tail -n 80 2>&1 || true
    } > /mnt/userdisk/.openpenos_boot_report.txt 2>&1 || true
    sync
fi

WAKE=0

while [ "${RUNNING}" -eq 1 ]; do
    ensure_adbd

    CUR_UDC="$(cat "${G}/UDC" 2>/dev/null || true)"
    if [ -z "${CUR_UDC}" ]; then
        WAKE=0
        bind_udc || true
    elif [ "${WAKE}" -eq 1 ]; then
        WAKE=0
        UDC="$(find_udc)"
        if [ -n "${UDC}" ] && is_pc_host_attached; then
            sleep 1.0
            CUR_UDC="$(cat "${G}/UDC" 2>/dev/null || true)"
            if [ -z "${CUR_UDC}" ]; then
                bind_udc || true
            else
                STATE="$(cat "/sys/class/udc/${UDC}/state" 2>/dev/null || true)"
                LINK_STATE="$(cat "/sys/kernel/debug/usb/${UDC}/link_state" 2>/dev/null || true)"
                if [ "${LINK_STATE}" = "Disconnected" ] || [ "${STATE}" != "configured" ]; then
                    log_kmsg "Rebinding USB gadget on replug (state=${STATE}, link=${LINK_STATE})"
                    echo "" > "${G}/UDC" 2>/dev/null || true
                    sleep 0.2
                    bind_udc || true
                fi
            fi
        fi
    fi

    [ "${RUNNING}" -eq 1 ] || break
    sleep 1 &
    SLEEP_PID="$!"
    wait "${SLEEP_PID}" 2>/dev/null || true
    kill "${SLEEP_PID}" 2>/dev/null || true
    SLEEP_PID=""
done

echo "" > "${G}/UDC" 2>/dev/null || true
if [ -n "${ADBD_PID}" ] && kill -0 "${ADBD_PID}" 2>/dev/null; then
    kill "${ADBD_PID}" 2>/dev/null || true
    wait "${ADBD_PID}" 2>/dev/null || true
fi
exit 0
EOF
chmod 0755 "${STAGE_DIR}/usr/local/sbin/openpenos-usb-gadget.sh"

cat > "${STAGE_DIR}/etc/systemd/system/openpenos-usb-gadget.service" << 'EOF'
[Unit]
Description=OpenPenOS USB ADB Gadget and Hardware Probe Logger
DefaultDependencies=no
After=systemd-udevd.service sys-kernel-config.mount
Before=sysinit.target

[Service]
Type=simple
ExecStart=/usr/local/sbin/openpenos-usb-gadget.sh
KillMode=control-group
TimeoutStopSec=5
Restart=always
RestartSec=2

[Install]
WantedBy=sysinit.target
EOF

# Enable openpenos-usb-gadget & hardware init, and mask unneeded desktop/cloud timers
mkdir -p "${STAGE_DIR}/etc/modules-load.d" "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants"
cat > "${STAGE_DIR}/etc/modules-load.d/openpenos.conf" << 'EOF'
sitronix_cf1216
sc031gs_x3s
phy_rockchip_csi2_dphy_hw
phy_rockchip_csi2_dphy
video_rkcif
video_rkisp
8723ds
EOF

cat > "${STAGE_DIR}/etc/asound.conf" << 'EOF'
pcm.!default {
    type asym
    playback.pcm "plug:spk_dmix"
    capture.pcm "plug:mic_pdm"
}

pcm.spk_dmix {
    type dmix
    ipc_key 5978293
    slave {
        pcm "hw:0,0"
        channels 2
        format S16_LE
        rate 48000
    }
}

pcm.mic_pdm {
    type dsnoop
    ipc_key 5978294
    slave {
        pcm "hw:0,1"
        channels 2
        format S16_LE
        rate 16000
    }
}
EOF

cat > "${STAGE_DIR}/usr/local/sbin/openpenos-hw-init.sh" << 'EOF'
#!/bin/sh
set -eu

# 0. Sync system UTC epoch from RK817 local-time (CST) RTC shared with stock firmware
/sbin/hwclock --hctosys --localtime >/dev/null 2>&1 || true

# 1. Configure RK817 Speaker + Dual PDM Mic routing
# Note: On X3S PCB, SDI0 is RK817 internal adc-for-loopback AEC reference, whereas physical
# dual MEMS PDM microphones are wired to pdmm0_sdi1 (SDI1) -> route PATH0 from SDI1!
amixer -c 0 sset 'Playback Path' 'SPK' >/dev/null 2>&1 || true
amixer -c 0 sset 'DAC' 215 >/dev/null 2>&1 || true
amixer -c 0 sset 'Capture MIC Path' 'Main Mic' >/dev/null 2>&1 || true
amixer -c 0 sset 'MIC Boost Gain' 2 >/dev/null 2>&1 || true
amixer -c 0 sset 'ADC PGA Gain' 12 >/dev/null 2>&1 || true
amixer -c 0 sset 'PDM Receive PATH0 Source Select' 'From SDI1' >/dev/null 2>&1 || true
amixer -c 0 sset 'PDM Receive PATH1 Source Select' 'From SDI0' >/dev/null 2>&1 || true

# 2. Seed RTL8723DS BT firmware & rtk_hciattach from read-only stock system_a if missing
if [ ! -f /lib/firmware/rtlbt/rtl8723d_fw ] && [ -b /dev/mmcblk1p10 ]; then
    mkdir -p /tmp/.stock_ro /lib/firmware/rtlbt /lib/firmware/rtl_bt /opt/openpenos/bin
    if mount -o ro /dev/mmcblk1p10 /tmp/.stock_ro 2>/dev/null; then
        cp -af /tmp/.stock_ro/lib/firmware/rtlbt/* /lib/firmware/rtlbt/ 2>/dev/null || true
        cp -f /tmp/.stock_ro/lib/firmware/rtlbt/rtl8723d_fw /lib/firmware/rtl_bt/rtl8723ds_fw.bin 2>/dev/null || true
        cp -f /tmp/.stock_ro/lib/firmware/rtlbt/rtl8723d_config /lib/firmware/rtl_bt/rtl8723ds_config.bin 2>/dev/null || true
        cp -f /tmp/.stock_ro/usr/bin/rtk_hciattach /opt/openpenos/bin/rtk_hciattach 2>/dev/null || true
        chmod 0755 /opt/openpenos/bin/rtk_hciattach 2>/dev/null || true
        umount /tmp/.stock_ro 2>/dev/null || true
    fi
fi

# 3. Unblock Bluetooth rfkill and attach RTL8723DS H5 UART if rtk_hciattach is available
for rfk in /sys/class/rfkill/rfkill*; do
    [ -e "$rfk/type" ] || continue
    if [ "$(cat "$rfk/type" 2>/dev/null)" = "bluetooth" ]; then
        echo 0 > "$rfk/soft" 2>/dev/null || true
        echo 1 > "$rfk/state" 2>/dev/null || true
    fi
done

if [ -x /opt/openpenos/bin/rtk_hciattach ] && ! pgrep -x rtk_hciattach >/dev/null 2>&1; then
    sleep 1
    /opt/openpenos/bin/rtk_hciattach -n -s 115200 /dev/ttyS1 rtk_h5 >/dev/null 2>&1 &
fi
EOF
chmod 0755 "${STAGE_DIR}/usr/local/sbin/openpenos-hw-init.sh"

cat > "${STAGE_DIR}/etc/systemd/system/openpenos-hw-init.service" << 'EOF'
[Unit]
Description=OpenPenOS Hardware Audio and Wireless Initialization
After=systemd-modules-load.service sound.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/local/sbin/openpenos-hw-init.sh

[Install]
WantedBy=multi-user.target
EOF

mkdir -p "${STAGE_DIR}/etc/udev/rules.d"
cat > "${STAGE_DIR}/usr/local/sbin/openpenos-usb-replug.sh" << 'EOF'
#!/bin/sh
systemctl kill -s USR1 --kill-who=main openpenos-usb-gadget.service 2>/dev/null || true
exit 0
EOF
chmod 0755 "${STAGE_DIR}/usr/local/sbin/openpenos-usb-replug.sh"

cat > "${STAGE_DIR}/etc/udev/rules.d/99-openpenos-usb-replug.rules" << 'EOF'
SUBSYSTEM=="udc", ACTION=="change", RUN+="/usr/local/sbin/openpenos-usb-replug.sh"
SUBSYSTEM=="android_usb", ACTION=="change", ENV{USB_STATE}=="DISCONNECTED", RUN+="/usr/local/sbin/openpenos-usb-replug.sh"
SUBSYSTEM=="power_supply", KERNEL=="usb", ACTION=="change", ENV{POWER_SUPPLY_ONLINE}=="1", RUN+="/usr/local/sbin/openpenos-usb-replug.sh"
SUBSYSTEM=="typec", KERNEL=="port0-partner", ACTION=="add", RUN+="/usr/local/sbin/openpenos-usb-replug.sh"
EOF

# 4. Isolated MiniApp storage (/userdisk, /userdata, /data -> userdata inside .openpenos_root)
mkdir -p "${STAGE_DIR}/userdisk/miniapp/data/mini_app/pkg" \
         "${STAGE_DIR}/userdisk/miniapp/data/mini_app/data" \
         "${STAGE_DIR}/userdisk/pstore" \
         "${STAGE_DIR}/userdisk/loli/datas" \
         "${STAGE_DIR}/userdata/cfg" \
         "${STAGE_DIR}/userdata/pstore" \
         "${STAGE_DIR}/userdata/applog" \
         "${STAGE_DIR}/etc/miniapp/resources" \
         "${STAGE_DIR}/etc/systemd/logind.conf.d" \
         "${STAGE_DIR}/etc/xdg/weston" \
         "${STAGE_DIR}/usr/local/bin"
ln -sfn userdata "${STAGE_DIR}/data"

cat > "${STAGE_DIR}/usr/local/bin/load_sys_cfg" << 'EOF'
#!/bin/sh
[ -n "${1:-}" ] || exit 1
CFG="/userdata/cfg/sys_config.conf"
[ -r "$CFG" ] || exit 1
awk -F= -v k="$1" '$1 == k { sub(/^[^=]*=/, ""); print; exit }' "$CFG"
EOF
chmod 0755 "${STAGE_DIR}/usr/local/bin/load_sys_cfg"

cat > "${STAGE_DIR}/usr/local/bin/save_sys_cfg" << 'EOF'
#!/bin/sh
KEY="${1:-}"
shift || true
VAL="$*"
[ -n "$KEY" ] && [ -n "$VAL" ] || exit 1
CFG="/userdata/cfg/sys_config.conf"
mkdir -p /userdata/cfg
TMP="${CFG}.tmp.$$"
if [ -r "$CFG" ]; then
    awk -F= -v k="$KEY" -v v="$VAL" '
        BEGIN { found = 0 }
        $1 == k { print k "=" v; found = 1; next }
        { print }
        END { if (!found) print k "=" v }
    ' "$CFG" > "$TMP"
else
    printf "%s=%s\n" "$KEY" "$VAL" > "$TMP"
fi
chmod 0644 "$TMP"
mv -f "$TMP" "$CFG"
EOF
chmod 0755 "${STAGE_DIR}/usr/local/bin/save_sys_cfg"

cat > "${STAGE_DIR}/usr/local/bin/iwgetid" << 'EOF'
#!/bin/sh
IFACE="wlan0"
RAW=0
for arg in "$@"; do
    case "$arg" in
        -r|--raw) RAW=1 ;;
        -*) ;;
        *) IFACE="$arg" ;;
    esac
done
SSID="$(wpa_cli -i "$IFACE" status 2>/dev/null | sed -n 's/^ssid=//p' | head -n 1)"
if [ -z "$SSID" ]; then
    SSID="$(iw dev "$IFACE" link 2>/dev/null | sed -n 's/^[[:space:]]*SSID: //p' | head -n 1)"
fi
[ -n "$SSID" ] || exit 1
if [ "$RAW" -eq 1 ]; then
    printf "%s\n" "$SSID"
else
    printf "%s     ESSID:\"%s\"\n" "$IFACE" "$SSID"
fi
EOF
chmod 0755 "${STAGE_DIR}/usr/local/bin/iwgetid"

cat > "${STAGE_DIR}/etc/systemd/logind.conf.d/10-openpenos.conf" << 'EOF'
[Login]
HandlePowerKey=ignore
HandleSuspendKey=ignore
EOF

cat > "${STAGE_DIR}/etc/xdg/weston/weston.ini" << 'EOF'
[core]
idle-time=0
require-input=false

[shell]
panel-position=none
locking=false
background-color=0xff000000

[output]
name=DSI-1
transform=rotate-270
EOF

cat > "${STAGE_DIR}/etc/systemd/system/openpenos-weston.service" << 'EOF'
[Unit]
Description=OpenPenOS Pure-Black Rotated Weston Compositor (Mali-G52 GLES2)
After=systemd-user-sessions.service dbus.service

[Service]
Type=simple
Environment=XDG_RUNTIME_DIR=/run/weston
ExecStartPre=/bin/sh -c "mkdir -p -m 0700 /run/weston && rm -f /tmp/weston.log && echo 65 > /sys/class/backlight/backlight/brightness"
ExecStart=/bin/sh -c "exec /usr/bin/weston --backend=drm-backend.so --seat=seat0 --continue-without-input --socket=wayland-0 --tty=1 --config=/etc/xdg/weston/weston.ini --log=/tmp/weston.log </dev/tty1"
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF

# 5. Wi-Fi (RTL8723DS wlan0) supplicant, DHCP, and DNS lease sync
mkdir -p "${STAGE_DIR}/etc/systemd/network"
if [ ! -f "${STAGE_DIR}/userdata/cfg/wpa_supplicant.conf" ]; then
cat > "${STAGE_DIR}/userdata/cfg/wpa_supplicant.conf" << 'EOF'
ctrl_interface=DIR=/run/wpa_supplicant GROUP=root
update_config=1
country=CN
p2p_disabled=1
EOF
chmod 0600 "${STAGE_DIR}/userdata/cfg/wpa_supplicant.conf"
fi

cat > "${STAGE_DIR}/etc/systemd/network/20-wlan0.network" << 'EOF'
[Match]
Name=wlan0

[Network]
DHCP=ipv4
IgnoreCarrierLoss=3s

[DHCPv4]
UseDNS=yes
UseRoutes=yes
RouteMetric=100
EOF

cat > "${STAGE_DIR}/etc/systemd/system/openpenos-wifi.service" << 'EOF'
[Unit]
Description=OpenPenOS RTL8723DS Wi-Fi Supplicant (wlan0)
After=openpenos-hw-init.service systemd-modules-load.service
Wants=systemd-networkd.service

[Service]
Type=simple
ExecStartPre=/bin/sh -c "for i in $(seq 1 50); do [ -d /sys/class/net/wlan0 ] && break; sleep 0.1; done; /usr/sbin/rfkill unblock wlan || true; /usr/sbin/ip link set wlan0 up"
ExecStart=/usr/sbin/wpa_supplicant -i wlan0 -D nl80211,wext -c /userdata/cfg/wpa_supplicant.conf
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF

cat > "${STAGE_DIR}/usr/local/sbin/openpenos-dns-sync.sh" << 'EOF'
#!/bin/sh
TMP="/run/resolv.conf.openpenos"
{
    echo "# Managed by OpenPenOS DHCP DNS Sync"
    echo "options timeout:1 attempts:1"
    for f in /run/systemd/netif/leases/*; do
        [ -f "$f" ] || continue
        sed -n "s/^DNS=//p" "$f" | tr " " "\n" | while read -r ns; do
            case "$ns" in
                ""|*.0|*.255|0.*|127.*) continue ;;
                *) echo "nameserver $ns" ;;
            esac
        done
    done
    echo "nameserver 223.5.5.5"
    echo "nameserver 119.29.29.29"
} | awk '!seen[$0]++' > "$TMP" && mv -f "$TMP" /etc/resolv.conf
EOF
chmod 0755 "${STAGE_DIR}/usr/local/sbin/openpenos-dns-sync.sh"

cat > "${STAGE_DIR}/etc/resolv.conf" << 'EOF'
# Managed by OpenPenOS DHCP DNS Sync
options timeout:1 attempts:1
nameserver 223.5.5.5
nameserver 119.29.29.29
EOF

cat > "${STAGE_DIR}/etc/systemd/system/openpenos-dns-sync.service" << 'EOF'
[Unit]
Description=Sync systemd-networkd DHCP DNS leases to /etc/resolv.conf

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/openpenos-dns-sync.sh
EOF

cat > "${STAGE_DIR}/etc/systemd/system/openpenos-dns-sync.path" << 'EOF'
[Unit]
Description=Watch systemd-networkd DHCP leases for DNS changes

[Path]
PathChanged=/run/systemd/netif/leases
Unit=openpenos-dns-sync.service

[Install]
WantedBy=multi-user.target
EOF

# 6. Install OpenFalcon clean-room MiniApp runtime and board DeviceProfile if built
if [ -x "${ROOT_DIR}/openfalcon/build/openpenos-${BOARD}/miniapp" ]; then
    make -C "${ROOT_DIR}/openfalcon" BOARD="${BOARD}" CROSS_COMPILE=aarch64-linux-gnu- SYSROOT="${ROOT_DIR}/build/bookworm-sysroot" DESTDIR="${STAGE_DIR}" install
elif [ -x "${ROOT_DIR}/openfalcon/build/aarch64/miniapp" ]; then
    make -C "${ROOT_DIR}/openfalcon" CROSS_COMPILE=aarch64-linux-gnu- SYSROOT="${ROOT_DIR}/build/bookworm-sysroot" DESTDIR="${STAGE_DIR}" install
fi
if [ -f "${ROOT_DIR}/boards/${BOARD}/openfalcon_profile.json" ]; then
    install -d "${STAGE_DIR}/etc/openfalcon"
    install -m 0644 "${ROOT_DIR}/boards/${BOARD}/openfalcon_profile.json" "${STAGE_DIR}/etc/openfalcon/device_profile.json"
fi

# 6b. Install OpenPenOS AI Daemon (openpen-aid) + ONNX/Sherpa runtime + default models if built
if [ -x "${ROOT_DIR}/build/openpen-aid-aarch64/openpen-aid" ]; then
    install -d "${STAGE_DIR}/usr/bin" "${STAGE_DIR}/usr/lib/openpen-ai" "${STAGE_DIR}/userdata/models"
    install -m 0755 "${ROOT_DIR}/build/openpen-aid-aarch64/openpen-aid" "${STAGE_DIR}/usr/bin/openpen-aid"
    install -m 0755 "${ROOT_DIR}/build/openpen-aid-aarch64/openpen-ai" "${STAGE_DIR}/usr/bin/openpen-ai"
    if [ -d "${ROOT_DIR}/build/ai-sdk/aarch64/sherpa_onnx/lib" ]; then
        cp -a "${ROOT_DIR}/build/ai-sdk/aarch64/sherpa_onnx/lib/"*.so* "${STAGE_DIR}/usr/lib/openpen-ai/"
    fi
    if [ -d "${ROOT_DIR}/build/ai-models" ]; then
        cp -a "${ROOT_DIR}/build/ai-models/"* "${STAGE_DIR}/userdata/models/"
    fi
fi

cat > "${STAGE_DIR}/etc/systemd/system/openpenos-aid.service" << 'EOF'
[Unit]
Description=OpenPenOS Clean-Room AI Service (OCR & Speech Recognition)
After=openpenos-hw-init.service
Wants=openpenos-hw-init.service

[Service]
Type=simple
Environment=PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
Environment=LD_LIBRARY_PATH=/usr/lib/openpen-ai
Environment=TZ=Asia/Shanghai
RuntimeDirectory=openpen
ExecStart=/usr/bin/openpen-aid --sock /run/openpen/ai.sock
ExecStopPost=-/bin/sh -c "echo 0 > /sys/class/leds/scan-white/brightness"
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF

cat > "${STAGE_DIR}/etc/systemd/system/openpenos-miniapp.service" << 'EOF'
[Unit]
Description=OpenFalcon Pure-Black MiniApp Runtime & Home Launcher
After=openpenos-weston.service openpenos-hw-init.service openpenos-wifi.service
Requires=openpenos-weston.service

[Service]
Type=simple
Environment=PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
Environment=XDG_RUNTIME_DIR=/run/weston
Environment=WAYLAND_DISPLAY=wayland-0
Environment=TZ=Asia/Shanghai
ExecStartPre=/bin/sh -c "for i in $(seq 1 50); do [ -S /run/weston/wayland-0 ] && exit 0; sleep 0.1; done; exit 1"
ExecStart=/usr/bin/miniapp
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF

mkdir -p "${STAGE_DIR}/etc/systemd/system/sysinit.target.wants" "${STAGE_DIR}/etc/systemd/system/sockets.target.wants"
rm -f "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants/wpa_supplicant.service"
ln -sf /lib/systemd/system/systemd-networkd.service \
    "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants/systemd-networkd.service"
ln -sf /lib/systemd/system/systemd-networkd.socket \
    "${STAGE_DIR}/etc/systemd/system/sockets.target.wants/systemd-networkd.socket"
ln -sf /etc/systemd/system/openpenos-wifi.service \
    "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants/openpenos-wifi.service"
ln -sf /etc/systemd/system/openpenos-dns-sync.path \
    "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants/openpenos-dns-sync.path"
ln -sf /etc/systemd/system/openpenos-usb-gadget.service \
    "${STAGE_DIR}/etc/systemd/system/sysinit.target.wants/openpenos-usb-gadget.service"
ln -sf /etc/systemd/system/openpenos-hw-init.service \
    "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants/openpenos-hw-init.service"
ln -sf /etc/systemd/system/openpenos-weston.service \
    "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants/openpenos-weston.service"
ln -sf /etc/systemd/system/openpenos-aid.service \
    "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants/openpenos-aid.service"
ln -sf /etc/systemd/system/openpenos-miniapp.service \
    "${STAGE_DIR}/etc/systemd/system/multi-user.target.wants/openpenos-miniapp.service"

for unit in apt-daily.timer apt-daily-upgrade.timer e2scrub_all.timer fstrim.timer systemd-networkd-wait-online.service; do
    ln -sf /dev/null "${STAGE_DIR}/etc/systemd/system/${unit}"
done

# Unversioned library symlinks and data dirs expected by stock MiniApps (e.g. NetEase Cloud Music)
ln -sf libcurl.so.4 "${STAGE_DIR}/usr/lib/aarch64-linux-gnu/libcurl.so"
ln -sf libsqlite3.so.0 "${STAGE_DIR}/usr/lib/aarch64-linux-gnu/libsqlite3.so"
mkdir -p "${STAGE_DIR}/userdisk/Favorite/netease" "${STAGE_DIR}/userdisk/Favorite/logs/netease"

# Clean apt package cache inside rootfs to keep image compact
rm -rf "${STAGE_DIR}/var/cache/apt/archives/"*.deb "${STAGE_DIR}/var/lib/apt/lists/"*

echo "[rootfs] Creating ${OUT_TAR} (gzip for BusyBox tar compatibility on stock X3S)..."
tar --numeric-owner -C "${STAGE_DIR}" -czf "${OUT_TAR}" .
echo "[rootfs] Done:"
ls -lh "${OUT_TAR}"
