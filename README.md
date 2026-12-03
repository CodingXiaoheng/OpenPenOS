# OpenPenOS

Open-source Linux firmware & dual-boot ecosystem for Rockchip-based smart dictionary pens, starting with **Youdao Dictionary Pen X3S (`RK3566` / `Cherry-3566`)**.

## Design Goals

- **Non-Destructive Stock Coexistence**: Dual-boots Stock Firmware (`Linux 4.19`) and OpenPenOS (`Rockchip Linux 6.1` + `Debian arm64`) via a `kexec` / `switch_root` DRM boot menu, storing the OpenPenOS rootfs cleanly inside `/userdisk/.openpenos_root`.
- **Zero-Flash Development Loop**: Pure-RAM USB boot (`Maskrom 0x0471/0x0472 -> RAM Fastboot -> ramboot.itb`) with hardware watchdog protection and `pstore`/`ramoops` crash logs during kernel bring-up.
- **Clean Multi-Developer Workflow**: Standalone `rockchip-linux/kernel` (`develop-6.1`) fetched into `sources/kernel` via `./scripts/bootstrap.sh`, keeping board device trees (`boards/`), custom drivers (`drivers/`), and minimal kernel patches (`patches/`) isolated and reproducible.
- **Community `.amr` MiniApp Compatibility & Offline NPU AI** *(Post-hardware bring-up)*: Open-source QuickJS + LVGL9 `.amr`-compatible container (`OpenFalcon`) paired with `RK3566` NPU local paper-scan OCR (`PP-OCRv4/v5`) and bilingual offline ASR (`sherpa-onnx`).

## Quick Start

```bash
# 1. Fetch standalone Rockchip Linux 6.1 kernel source
make bootstrap

# 2. Build kernel Image + X3S Device Tree + Pure-RAM FIT image
make BOARD=youdao-x3s all
```

## Repository Layout

- `boards/youdao-x3s/` — X3S device tree (`dts/`), `kernel_defconfig`, hardware pinout (`HARDWARE.md`), and stock 4.19 reference dumps (`stock-ref/`).
- `drivers/` — Out-of-tree / ported peripheral drivers (e.g. touchscreen).
- `patches/kernel-6.1/` — Minimal numbered patches applied to `sources/kernel`.
- `bootmenu/` — Stage-1 DRM graphical boot selector & `kexec` handoff.
- `rootfs/` — Reproducible Debian `arm64` `minbase` rootfs builder.
- `scripts/` & `tools/` — Bootstrap, out-of-tree kernel build, and USB RAM-boot packaging scripts.
