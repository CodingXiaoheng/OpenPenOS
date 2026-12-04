# OpenPenOS

Open-source Linux firmware, dual-boot loader, and pure-black MiniApp ecosystem for Rockchip-based smart dictionary pens, starting with **Youdao Dictionary Pen X3S (`RK3566` / `Cherry-3566`)**.

## Highlights

- **Non-Destructive eMMC `boot_b` Dual-Boot**: Preserves Stock Firmware (`boot_a`, `Linux 4.19.111`) completely untouched. Flashes a compact LZ4-compressed `Linux 6.1.172` + `OpenPenBoot` DRM touch boot menu into unused `boot_b` via a bare-metal `zglue` decompressor stub, supporting touch/key selection between Stock OS (`kexec` jump) and OpenPenOS (`switch_root` into `/userdisk/.openpenos_root`).
- **Complete X3S Hardware Support (`Linux 6.1.172`)**: VOP2 MIPI-DSI (`480×800`, `800×254` visible strip), Sitronix CF1216 touch (`drivers/touchscreen/`), RK817 PMIC/battery/charger/codec (speaker + dual PDM mics), SmartChip `SC031GS` 120fps global-shutter pen-tip camera (`drivers/camera/`) + white fill LED, `RTL8723DS` 2.4GHz Wi-Fi & H5 Bluetooth, RK3566 NPU (`rknpu` `0.9.8`) & **Mali-G52 Bifrost GPU** (`panfrost` + Mesa GLES 3.1 / `kmsro` zero-copy `VOP2` scanout, `200–600 MHz` DVFS + 50ms runtime-PM autosuspend), hardware watchdog handover, and USB Type-C hot-replug ADB re-enumeration.
- **100% Clean-Room `.amr` MiniApp Runtime (`OpenFalcon`)**: MIT-licensed runtime submodule (`openfalcon/`) built on hardened **QuickJS `2025-09-13`** (with `2020-07-05` `BC_VERSION=1` `.js.bin` compatibility), clean-room `JQuick` C++ plugin ABI (`libJQuickBase.so` / `libjsapi_proxy.so`), Vue 2 `nvue` Flexbox engine, **Left/Right-Hand Grip 180° screen & touch orientation**, and **Mali-G52 GPU-accelerated Wayland-EGL + OpenGL ES 2.0 strip renderer** (analytical SDF rounded cards/borders, cached glyph/image GPU textures, hardware GLES2 rotated Weston, pure-black direct-scan & tap-voice IME, and `Cairo-SHM` fallback)—running unmodified `.amr` packages such as `PStore` inside isolated `/.openpenos_root/userdisk/` storage.
- **Framework-Agnostic On-Device AI Service (`openpen-aid`)**: Standalone MIT daemon (`services/openpen-aid/`) & CLI (`openpen-ai`) over `/run/openpen/ai.sock`, combining a zero-drop 120fps **OpenCV** optical-flow + pushbroom narrow-slit + DP minimum-error seam scan stitcher, bilingual printed/handwritten OCR (`PP-OCRv5_mobile`), `SDI1` MEMS PDM microphone speech recognition (`SenseVoiceSmall` INT8), and live runtime model hot-swapping (`/userdata/models/{ocr,asr}/`).
- **Zero-Flash USB RAM-Boot Loop**: Supports pure-RAM development boot (`Maskrom -> RAM U-Boot -> ramboot.itb`) via `./tools/usb-ramboot.sh` with `pstore`/`ramoops` crash persistence before touching eMMC `boot_b`.

## Quick Start

```bash
# 1. Fetch Rockchip Linux 6.1 kernel, RTL8723DS driver, submodules, and Bookworm arm64 sysroot
make bootstrap

# 2. Build kernel, OpenPenBoot dual-boot menu, ramboot.itb, boot_b.img, and OpenFalcon runtime
make BOARD=youdao-x3s all

# 3. Package reproducible Debian 12 (Bookworm) arm64 rootfs tarball
make BOARD=youdao-x3s rootfs
```

## Repository Layout

- `boards/youdao-x3s/` — X3S device tree (`dts/rk3566-youdao-x3s.dts`), `kernel_defconfig`, hardware pinout (`HARDWARE.md`), and stock reference dumps (`stock-ref/`).
- `bootmenu/` — `OpenPenBoot` DRM touch dual-boot selector, `openpenos-kexec-stock` stock-OS jumper, and bare-metal `zglue` LZ4 decompressor stub.
- `drivers/` — Ported peripheral kernel modules (`camera/sc031gs_x3s.c`, `touchscreen/sitronix_cf1216.c`).
- `openfalcon/` — Git submodule for the standalone MIT-licensed **OpenFalcon** `.amr` MiniApp runtime, launcher, and `miniapp_cli`.
- `patches/kernel-6.1/` — Minimal numbered patches applied to `sources/kernel`.
- `rootfs/` — Rootless reproducible Debian 12 (`bookworm`) `arm64` rootfs builder (`build-debian-rootfs.sh`).
- `services/openpen-aid/` — Standalone clean-room OCR, 120fps pen-scan stitcher, and ASR system daemon (`openpen-aid`) + `openpen-ai` CLI.
- `scripts/` & `tools/` — Kernel/sysroot/AI-SDK bootstrap scripts, initramfs builder, `ramboot.itb` / `boot_b.img` packers, USB RAM-boot runner, and `boot_b` flasher.
