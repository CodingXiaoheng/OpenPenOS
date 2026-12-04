# Youdao Dictionary Pen X3S (`Cherry-3566_V0`) Hardware Reference

Verified from live running stock firmware (`Linux 4.19.161`) and decompiled `boot_b` DTB (`stock-ref/rk3566-x3s-stock-4.19.dts`).

## 1. Core Platform

- **SoC**: Rockchip `RK3566` (4x Cortex-A55, Mali-G52 GPU, VOP2, RGA2, 0.8 TOPS RKNN NPU @ `fde40000`)
- **Board Compatible**: `"rockchip,rk3566-cherry"`, `"rockchip,rk3566"`
- **PCBA String**: `Cherry-3566_V0`
- **RAM**: 1 GiB (`0x00200000 - 0x3fffffff`; `ramoops` @ `0x00110000`, size `0xf0000`)
- **Storage**: 16 GiB eMMC (`mmcblk1` on `fe310000.sdhci`, HS200), `/userdisk` (`mmcblk1p14`, 6.5 GiB native `ext4`)
- **Boot Security**: Non-Secure (`RKNS`), OTP public-key hash unprogrammed, unsigned FIT `boot_a`/`boot_b` (16 MiB each)
- **Debug UART**: `uart2` (`0xfe660000`, `ttyFIQ0` @ 1500000)

## 2. Power Rails & IO Domains (`RK817` @ I2C0 `0x20`)

> **CRITICAL**: `vdd_buck2` is a shared rail feeding CPU + GPU + NPU + DMC. IO voltage domains (`pmuio1/2`, `vccio1..6`) MUST match hardware wiring below to avoid pad damage.

| Regulator | Voltage | Consumers |
| :--- | :--- | :--- |
| `vcc3v8_sys` | 3800 mV | System VSYS input |
| `vdd_buck2` | 900–1350 mV | Shared: `cpu0`, `gpu`, `rknpu`, `dmc` |
| `vdd_0v9_buck` | 1000 mV | Core logic 0.9V/1.0V |
| `vdda_0v9` / `vdda0v9_pmu` | 900 mV | Analog / PMU 0.9V |
| `vcca1v8_pmu` | 1800 mV | PMU 1.8V |
| `vcc3v3_pmu` | 3000 mV | **`pmuio1-supply`**, **`pmuio2-supply`** |
| `vccio_acodec` | 3000 mV | **`vccio1-supply`** |
| `vcc_3v3` | 3000 mV | **`vccio3-supply`**, **`vccio4-supply`** |
| `vcc_1v8` | 1800 mV | **`vccio5-supply`**, `saradc-vref` |
| `vcc1v8_dvp` | 1800 mV | **`vccio6-supply`**, `sc031gs-dovdd` |
| `vdd1v5_dvp` | 1500 mV | `sc031gs-dvdd` |
| `vcc2v8_dvp` | 2800 mV | `sc031gs-avdd` |
| `vcc_lcd` | 3300 mV | `dsi-panel-power`, `sitronix-1-0055-power` |
| `boost` / `otg_switch` | 5000 mV | USB OTG 5V VBUS boost |

## 3. Verified GPIO Pinout

| Linux GPIO | Rockchip Pin | Direction | Function |
| :--- | :--- | :--- | :--- |
| `gpio-3` | `GPIO0_A3` | IN | `rk817` PMIC IRQ |
| `gpio-14` | `GPIO0_B6` | OUT | Type-C analog audio / USB switch |
| `gpio-15` | `GPIO0_B7` | IN | `fusb302` Type-C CC controller `int-n` |
| `gpio-16` | `GPIO0_C0` | OUT | `RTL8723DS` WLAN `poweren` |
| `gpio-17` | `GPIO0_C1` | IN | `RTL8723DS` WLAN `host_wake_irq` |
| `gpio-18` | `GPIO0_C2` | OUT | Touchscreen (`Sitronix cf1216`) reset |
| `gpio-20` | `GPIO0_C4` | IN | Touchscreen (`Sitronix cf1216`) IRQ |
| `gpio-21` | `GPIO0_C5` | OUT | `RTL8723DS` BT reset |
| `gpio-77` | `GPIO2_B5` | OUT | `ttyS1` BT UART RTS |
| `gpio-82` | `GPIO2_C2` | IN | Pen-tip micro-switch Left (`left_input`) |
| `gpio-83` | `GPIO2_C3` | IN | Pen-tip micro-switch Right (`right_input`) |
| `gpio-84` | `GPIO2_C4` | OUT | Pen-tip White Fill LED (OCR scan light) |
| `gpio-85` | `GPIO2_C5` | OUT | Pen-tip IR Fill LED (OID dot-matrix light) |
| `gpio-111` | `GPIO3_B7` | OUT | MIPI-DSI Panel `enable-gpios` |
| `gpio-113` | `GPIO3_C1` | OUT | MIPI-DSI Panel `reset-gpios` |
| `gpio-138` | `GPIO4_B2` | OUT | `SC031GS` Camera `pwdn-gpios` |

## 4. I2C Bus Map

- **`i2c0` (`fdd40000`)**:
  - `0x20`: `rockchip,rk817` (PMIC + Charger + Battery Gauge + Audio Codec + Power Key)
  - `0x22`: `fairchild,fusb302` (USB Type-C CC / Role Switch / Analog Headphone Detection)
- **`i2c1` (`fe5a0000`)**:
  - `0x55`: `sitronix,cf1216` (Active Touchscreen on `Cherry-3566_V0`)
  - `0x48`: `chipone-ts` (Unpopulated alternate touch footprint)
- **`i2c2` (`fe5b0000`)**:
  - `0x30`: `smartsens,sc031gs` (Active 640x480 @ 120fps Global-Shutter Monochrome Scan Sensor, `Y10_1X10` -> `csi2-dphy0` -> `rkisp_vir0`)
  - `0x31` / `0x60`: `sc035hgs` / `ov7251` (Unpopulated alternate sensor footprints)

## 5. Verified Subsystem Parameters (Linux 6.1.172 Bring-Up)

- **Display (`ST7701S` MIPI-DSI0 2-lane)**:
  - Full controller mode: `480×800` @ `60.66 Hz` (`clock-frequency = 29700000`, `bpc = 8`, `RGB888`).
  - **Visible Physical Window**: `254×800` centered horizontally at **`x_offset = 113`** (`x = 113..366`, rotated 270° in landscape pen grip).
  - **VOP2 Power Domain Note**: `vop` core logic runs on fixed 1.0V `vdd_0v9_buck` (`vdd_logic`), NOT `vdd_buck2`. Do not attach `vop-supply = <&vdd_buck2>` or VOP OPP initialization will clamp `vdd_buck2` to `<= 1.0V` and block CPU/NPU boost frequencies.
- **Touchscreen (`Sitronix CF1216`, `1-0055`, `drivers/touchscreen/sitronix_cf1216.c`)**:
  - Chip ID: `0c:05:0e`, Firmware: `0x1c` (`5.68.1.56`), Native sensor resolution: `254×800`, `max_touches = 2`.
  - Hardware Reset (`GPIO0_C2`): Active-low physical pulse (`1 -> 10ms -> 0 -> 10ms -> 1 -> 150ms`), powered by `vcc_lcd` (`3.3V`).
  - I2C Timing: 1-byte register write followed by `>= 50 us` MCU turnaround delay before data read.
  - Touch Report (`0x11`): Byte 0 = key mask; 4-byte finger slots at `0x12 + 4*i` (`valid = p[0] & 0x80`, `raw_x = p[1] | ((p[0] & 0x70) << 4)`, `x = raw_x + 113`, `y = p[2] | ((p[0] & 0x0f) << 8)`), `IRQF_TRIGGER_FALLING | IRQF_ONESHOT`.
- **Audio (`RK817` Codec, `simple-audio-card`)**:
  - Speaker Playback: `hw:0,0` (`fe410000.i2s-rk817-hifi`, `48000 Hz` S16_LE stereo), enabled via `amixer -c 0 sset 'Playback Path' 'SPK'`.
  - Dual Microphone Capture: **`hw:0,1`** (`fe440000.pdm-rk817-voice`, `16000 Hz` S16_LE). Physical dual MEMS PDM microphones are wired to **`pdmm0_sdi1` (`SDI1`)** while `SDI0` carries RK817's `adc-for-loopback` speaker AEC reference; route `PATH0` to `SDI1` via `amixer -c 0 sset 'PDM Receive PATH0 Source Select' 'From SDI1'`.
- **Type-C USB / Analog Audio Mux**:
  - `GPIO0_B6` (`gpio-14`): `1` routes Type-C D+/D- to RK3566 USB2 PHY (`u2phy0_otg`); `0` routes to RK817 analog headphone output. Held HIGH via `typec-usb-mux-hog`.
- **Wireless (`Realtek RTL8723DS`)**:
  - Wi-Fi: SDIO `mmc0` (`024C:D723`, `8723ds.ko` from `lwfinger/rtl8723ds` with embedded firmware).
  - Bluetooth: UART1 `/dev/ttyS1` (`rtk_h5` 3-wire H5 @ 115200 -> high-speed, firmware `/lib/firmware/rtlbt/rtl8723d_fw` + `rtl8723d_config`, `rfkill` unblocked).
- **Scan Camera (`SmartSens SC031GS`, `2-0030`, `drivers/camera/sc031gs_x3s.c`)**:
  - Mode: `640×480` @ **`120.0 fps`** 1-lane MIPI-CSI2 `Y10_1X10` (`hts = 0x036e`, `vts = 0x02ab`, `exp_def = 0x0052`), optical prism flip `{0x3220, 0x10}`, post-stream OTP load `{0x4418, 0x08}`, `{0x4419, 0x8e}`.
  - Per-unit factory crop calibration stored in Rockchip `vendor_storage` key `VENDOR_CUSTOM_ID_0D` (default fallback: `top=80,left=224,width=208,height=320`, `exposure=74,analogue_gain=45`).
- **RKNPU**: `fde40000.npu` (`rknpu` + `rknpu_mmu`, 0.8 TOPS INT8/FP16).
- **Mali-G52 Bifrost GPU (`fde60000.gpu`, `panfrost`)**:
  - Hardware ID: `mali-g52 id 0x7402 major 0x1 minor 0x0`, open-source mainline `panfrost` DRM + Debian Bookworm Mesa (`OpenGL ES 3.1`, `kmsro` `rockchip_dri.so` + `panfrost_dri.so`).
  - DT & Kernel Requirements: `interrupt-names = "gpu", "mmu", "job"`, `clock-names = "gpu", "bus"` (`<&scmi_clk 1>` DVFS + `<&cru CLK_GPU>` gate), `200/300/400/600 MHz` OPPs on shared `vdd_buck2` (`950–1350 mV`), and `# CONFIG_DRM_IGNORE_IOTCL_PERMIT is not set` (prevents `drm_getunique` NULL dereference on render nodes).
