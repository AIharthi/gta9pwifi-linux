# Mainline Linux on Samsung Galaxy Tab A9+ Wi-Fi (`SM-X210` / `SM-X210R` / `gta9pwifi`)

> **Important:** Please read [`DISCLAIMER.md`](DISCLAIMER.md) before unlocking your bootloader or flashing any images.

A reproducible mainline **Linux 7.3.8 (`arm64`)** port for the **Samsung Galaxy Tab A9+ Wi-Fi (`SM-X210` / `SM-X210R`, Qualcomm SM6375)** with native **SM6375 DPU 6.9 / DSI0 DRM/KMS** display, Adreno 619 GPU acceleration, touchscreen, Wi-Fi, quad speakers, battery fuel gauge, USB-C gadget networking, **multiple desktop environment choices** (`gnome`, `plasma`, `phosh`, `xfce`, `mango`, `none`), and a one-command hardware diagnostic tool (`gta9p-diag`).

![Desktop Waybar Screenshot](docs/screenshots/desktop-waybar.png)

---

## Hardware Support Matrix

| Subsystem | Hardware / Driver | Status | Notes |
| --- | --- | --- | --- |
| **SoC / Core** | Qualcomm SM6375 (`sm6375-samsung-gta9pwifi.dts`) | Working | SMP, timers, RPM SMD, regulators, SPMI PMICs (`pm6125`, `pmr735a`, `pmk8350`) |
| **Storage** | UFS (`qcom,sm6115-ufshc`) | Working | Mapped without ICE region (`0x04804000`, `0x3000`) |
| **Display (ICNL9951R)** | Native SM6375 DRM/KMS (`msm_dpu` + `dispcc-sm6375` + `panel_icnl9951r.ko`) | Working | DSC 1.1 video mode (1200×1920, 60 Hz) + DCS `0x51` backlight; `simpledrm` still works as fallback |
| **Display (FT8203 / SM-X210R)** | `panel_ft8203.ko` + `sm6375-samsung-gta9pwifi-ft8203.dtb` | Experimental / Untested | All 3 stock variants (`wt`, `apf_boe`, `dsbj`) auto-selected from `/chosen/bootargs`; see [`docs/DEBUGGING.md`](docs/DEBUGGING.md) |
| **Display (HX83102J / SM-X210R)** | `panel_hx83102j.ko` + `sm6375-samsung-gta9pwifi-hx83102j.dtb` | Experimental / Untested | All 3 stock variants (`starry`, `starry_agc`, `lide`) auto-selected from `/chosen/bootargs`; see [`docs/DEBUGGING.md`](docs/DEBUGGING.md) |
| **GPU** | Adreno 619 (`freedreno` / `msm` via GMU wrapper) | Working | Patched `gpucc-sm6375.c` + `a6xx_catalog.c` + `a615_zap.mdt` |
| **Touchscreen (Chipone)** | Chipone ICNL9951R TDDI (`spi0`, `chipone_tddi.ko`) | Working | Multi-touch + 180° libinput calibration matrix |
| **Touchscreen (FocalTech)** | FocalTech FT8203 SPI v2 (`spi0`, `focaltech_ft8203_spi.ko`) | Experimental / Untested | Zero-flash PRAM FW loader (`focaltech_ft8203_fw_*.bin` from stock `vendor.img`), MT-B, diagnostic sysfs |
| **Touchscreen (Himax)** | Himax HX83102J SPI (`spi0`, `himax_hx83102j_spi.ko`) | Experimental / Untested | Zero-flash ISRAM/DSRAM FW loader (`himax_hx83102j_fw_*.bin` from stock `vendor.img`), `SPI_MODE_3`, MT-B, diagnostic sysfs |
| **Wi-Fi** | Qualcomm WCN3990 (`ath10k_snoc` + `remoteproc_mss`) | Working | Requires `qrtr-ns`, `protection-domain-mapper`, `tqftpserv`, `rmtfs` + stock `wlanmdsp.mbn` / `board.bin` |
| **Quad Speakers** | 4× FourSemi FS1958 (`i2c10` `0x34..0x37`) + LPASS SEC_TDM | Working | Custom `snd-soc-fs1958.ko`, LPASS LPI pinctrl, `sm8250.c`, and patched `q6afe` TDM group/lane/slot-v2 |
| **Battery** | CellWise CW2217 fuel gauge (`i2c8` `0x64`) | Working | Read-only `cw2217_battery.ko` exposing SOC%, voltage, current, and temperature |
| **USB-C** | DWC3 Peripheral (`usb_1`) ConfigFS Gadget | Working | RNDIS/ECM/NCM Ethernet (`172.16.42.1`) + ADB |
| **Hardware Keys** | Power (`pm8941_pwrkey`), Vol- (`pon_resin`), Vol+ (`pmr735a` GPIO 1) | Working | Volume capped at 100% in MangoWC & Waybar |
| **Bluetooth** | WCN3990 HCI (`hci0`) | Partial / WIP | Needs public BD address (`boot/bt-bdaddr.service`); skipped in daily driver setup |
| **Cameras / Sensors / Suspend** | — | Untested / WIP | Not yet enabled in DT |

---

## Repository Structure

```text
gta9pwifi-linux/
├── DISCLAIMER.md                   # Safety, Knox, bricking, and firmware legal notice
├── docs/
│   ├── DEBUGGING.md                # Diagnostic guide, FT8203/HX83102J bring-up, register diffs
│   ├── HOW_IT_WAS_DONE.md          # Deep-dive engineering log of every fix
│   └── PORTING_TO_OTHER_DISTROS.md # Guide for Arch, postmarketOS/Alpine, Fedora, Ubuntu, NixOS
├── dts/                            # ICNL9951R base DTS + FT8203 & HX83102J (SM-X210R) DTS + empty DTBO overlay
├── kernel/
│   ├── config/gta9pwifi.config     # Tested kernel config fragment (incl. DRM_MSM, DISPCC_6375)
│   ├── patches/                    # Minimal -p1 patches on top of Linux 7.3.8
│   └── drivers/                    # Out-of-tree: chipone_tddi, focaltech_ft8203, himax_hx83102j, panel_icnl9951r, panel_ft8203, panel_hx83102j, fs1958, cw2217_battery, gta9p_dsi_bl
├── boot/                           # Initramfs init, USB-C gadget, systemd units, mkdtbo.py
├── desktop/                        # MangoWC touch/OSK patch + Waybar + Fuzzel + udev + UCM2 audio configs
└── scripts/                        # End-to-end build, firmware extraction, DE installer, and gta9p-diag
```

---

## Quick Start

1. **Read [`DISCLAIMER.md`](DISCLAIMER.md).**
2. **Extract proprietary firmware from your own tablet's stock images** (including `focaltech_ft8203_fw_*.bin` and `himax_hx83102j_fw_*.bin` for SM-X210R):
   ```bash
   ./scripts/extract-firmware.sh --vendor /path/to/vendor.img --modem /path/to/NON-HLOS.bin --out ./firmware
   ```
3. **Build kernel, modules, and all three DTBs (`icnl9951r` + `ft8203` + `hx83102j`):**
   ```bash
   ./scripts/build-kernel.sh --out ./out
   ```
4. **Build boot images:**
   ```bash
   # Standard SM-X210 (ICNL9951R, One UI 6 / header v4):
   ./scripts/build-boot-images.sh --kernel-out ./out --out ./out/boot-images --panel icnl9951r

   # SM-X210R / FT8203 (pass --header-version 3 on One UI 7 with no init_boot partition):
   ./scripts/build-boot-images.sh --kernel-out ./out --out ./out/boot-images --panel ft8203 --busybox /path/to/busybox-aarch64

   # SM-X210R / Himax HX83102J (starry / starry_agc / lide):
   ./scripts/build-boot-images.sh --kernel-out ./out --out ./out/boot-images --panel hx83102j --busybox /path/to/busybox-aarch64
   ```
5. **Install hardware base + your choice of desktop environment on the tablet:**
   ```bash
   # Choices: gnome | plasma | phosh | xfce | mango | none
   # --panel auto detects icnl9951r, ft8203, or hx83102j from /proc/cmdline
   sudo ./scripts/install-desktop.sh --distro debian --de gnome --panel auto --user aurora
   ```
6. **Run diagnostics (especially if testing SM-X210R / FT8203 / HX83102J):**
   ```bash
   sudo gta9p-diag
   ```

---

## Documentation
- **[Debugging & SM-X210R Bring-Up](docs/DEBUGGING.md)** — `gta9p-diag`, bootloader-vs-`msm_dpu` register diffing, stock DT dumping, and `focaltech_ft8203_spi` / `himax_hx83102j_spi` testing.
- **[How It Was Done](docs/HOW_IT_WAS_DONE.md)** — Detailed walkthrough of the bootloader quirks, GPU clock/GMU fixes, Chipone touchscreen port, WCN3990 Wi-Fi, LPASS `SECONDARY_TDM` quad-speaker bring-up, CW2217 battery driver, and MangoWC touch/OSK patches.
- **[Porting to Other Distros](docs/PORTING_TO_OTHER_DISTROS.md)** — Everything needed to run this port on **Arch Linux ARM**, **postmarketOS / Alpine**, **Fedora**, **Ubuntu**, or **NixOS**.
