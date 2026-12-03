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
  - `0x30`: `smartsens,sc031gs` (Active 640x480 @ 120fps Global-Shutter Monochrome Scan Sensor, `Y10_1X10` -> `csi2-dphy0`)
  - `0x31` / `0x60`: `sc035hgs` / `ov7251` (Unpopulated alternate sensor footprints)
