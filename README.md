# Mainline Linux on Samsung Galaxy Tab A9+ Wi-Fi (`SM-X210` / `gta9pwifi`)

> **Important:** Please read [`DISCLAIMER.md`](DISCLAIMER.md) before unlocking your bootloader or flashing any images.

A complete, reproducible mainline **Linux 7.3.8 (`arm64`)** port for the **Samsung Galaxy Tab A9+ Wi-Fi (`SM-X210`, Qualcomm SM6375)** with GPU acceleration, touchscreen, Wi-Fi, quad speakers, battery fuel gauge, USB-C gadget networking, and a touch-first **MangoWC** Wayland desktop.

![Desktop Waybar Screenshot](docs/screenshots/desktop-waybar.png)

---

## Hardware Support Matrix

| Subsystem | Hardware / Driver | Status | Notes |
| --- | --- | --- | --- |
| **SoC / Core** | Qualcomm SM6375 (`sm6375-samsung-gta9pwifi.dts`) | Working | SMP, timers, RPM SMD, regulators, SPMI PMICs (`pm6125`, `pmr735a`, `pmk8350`) |
| **Storage** | UFS (`qcom,sm6115-ufshc`) | Working | Mapped without ICE region (`0x04804000`, `0x3000`) |
| **Display** | `simpledrm` (1920×1200, 60 Hz) | Working | Uses bootloader `cont_splash_mem` (`0x85200000`); rotated 270° to landscape in MangoWC |
| **GPU** | Adreno 619 (`freedreno` / `msm` via GMU wrapper) | Working | Patched `gpucc-sm6375.c` + `a6xx_catalog.c` + `a615_zap.mdt` |
| **Touchscreen** | Chipone ICNL9951R TDDI (`spi0`, `chipone_tddi.ko`) | Working | Multi-touch + MangoWC tap-to-focus & 3-finger gestures |
| **Wi-Fi** | Qualcomm WCN3990 (`ath10k_snoc` + `remoteproc_mss`) | Working | Requires `qrtr-ns`, `pd-mapper`, `tqftpserv`, `rmtfs` + stock `wlanmdsp.mbn` / `board.bin` |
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
│   ├── HOW_IT_WAS_DONE.md          # Deep-dive engineering log of every fix
│   └── PORTING_TO_OTHER_DISTROS.md # Guide for Arch, postmarketOS/Alpine, Fedora, Ubuntu, NixOS
├── dts/                            # Mainline Device Tree & empty DTBO overlay
├── kernel/
│   ├── config/gta9pwifi.config     # Tested kernel config fragment
│   ├── patches/                    # 4 minimal -p1 patches on top of Linux 7.3.8
│   └── drivers/                    # Out-of-tree drivers: chipone_tddi, fs1958, cw2217_battery
├── boot/                           # Initramfs init, USB-C gadget, systemd units, mkdtbo.py
├── desktop/                        # MangoWC 0.19.15 touch/OSK patch + Waybar + Fuzzel + SDDM configs
└── scripts/                        # End-to-end build, firmware extraction, and install scripts
```

---

## Quick Start

1. **Read [`DISCLAIMER.md`](DISCLAIMER.md).**
2. **Extract proprietary firmware from your own tablet's stock images** (TWRP or stock AP/BL/CP dump):
   ```bash
   ./scripts/extract-firmware.sh --vendor /path/to/vendor.img --modem /path/to/NON-HLOS.bin --out ./firmware
   ```
3. **Run the guided installer** (or invoke the modular scripts individually):
   ```bash
   ./scripts/install.sh
   ```
   Or build step by step:
   ```bash
   ./scripts/build-kernel.sh --out ./out
   ./scripts/build-boot-images.sh --kernel-out ./out --out ./out/boot-images
   ./scripts/install-desktop.sh --distro debian --user aurora
   ```

---

## Documentation
- **[How It Was Done](docs/HOW_IT_WAS_DONE.md)** — Detailed walkthrough of the bootloader quirks, GPU clock/GMU fixes, Chipone touchscreen port, WCN3990 Wi-Fi, reverse-engineered LPASS `SECONDARY_TDM` quad-speaker bring-up, CW2217 battery driver, and MangoWC touch/OSK patches.
- **[Porting to Other Distros](docs/PORTING_TO_OTHER_DISTROS.md)** — Everything needed to run this port on **Arch Linux ARM**, **postmarketOS / Alpine**, **Fedora**, **Ubuntu**, or **NixOS**.
