# Debugging & Hardware Bring-Up Guide (`SM-X210` / `SM-X210R`)

This guide helps diagnose display, DSC, touchscreen, audio, and Wi-Fi issues — especially on **SM-X210R** units with either the **FocalTech FT8203 TDDI** or **Himax HX83102J TDDI** panel and SPI touchscreen.

---

## 1. One-Command Diagnostic Report

Run this on the tablet as root (works under `simpledrm`, native `msm_dpu`, or SSH):

```bash
sudo gta9p-diag
# or, before running install-desktop.sh:
sudo ./scripts/gta9p-diag.sh
```

It saves a single redacted report to `/tmp/gta9p-diag-YYYYMMDD-HHMMSS.txt` and prints a short summary. Attach that file to your GitHub issue.

What it collects (and what it protects):
- **Automatically redacted:** serial numbers, Wi-Fi/BT MAC addresses, and any `psk=`/`password=` strings.
- **Included:** `/proc/cmdline` (`msm_drm.dsi_display0=`), kernel & loaded modules, DRM cards/modes/backlight, **safe read-only MMIO register dump** (`DSI0`, `DSI0_PHY`, `DPU_DSC_0`, `DPU_INTF_1`), `clk_summary`, `/proc/interrupts`, SPI devices & `focaltech_ft8203_spi` / `himax_hx83102j_spi` sysfs (`status`, `last_packet`, `reg_dump`), `/proc/bus/input/devices`, GPIO states, firmware file listing (names + sizes only), ALSA, battery, network link states, systemd service status, and filtered `dmesg`.
- **Safety guardrails:** Never reads write-only `DSI0` offsets `0x114`/`0x118` (SIGBUS), never reads `/sys/kernel/debug/regmap/5990000.clock-controller/registers`, and never touches Chipone `misc/diffdata` or `debug_spi`.

---

## 2. SM-X210R / FocalTech FT8203 Bring-Up Checklist

1. **Check the panel string advertised by your bootloader:**
   ```bash
   grep -o 'msm_drm\.dsi_display0=[^ ]*' /proc/cmdline
   ```
   Supported FT8203 variants (auto-selected from `/chosen/bootargs` by `panel_ft8203`):
   - `ft8203_wt_dsi_vdo_90hz_focaltech` (`focaltech,ft8203-wt`)
   - `focaltech_ft8203_wt_dsi_vdo_90hz_apf_boe` (`focaltech,ft8203-apf-boe`)
   - `dsbj_ft8203_wt_dsi_vdo_90hz_inx` (`focaltech,ft8203-dsbj-inx`)

2. **Extract FocalTech touch firmware from your stock `vendor.img`:**
   ```bash
   ./scripts/extract-firmware.sh --vendor /path/to/vendor.img --modem /path/to/NON-HLOS.bin --out /path/to/rootfs/lib/firmware
   ```
   FT8203 is **zero-flash** — `focaltech_ft8203_spi` downloads the PRAM firmware on every boot from `/lib/firmware/qcom/sm6375/samsung/gta9pwifi/`:
   - `focaltech_ft8203_fw_boe.bin` (default / `apf_boe` / `wt`)
   - `focaltech_ft8203_fw_dsbj.bin` (`dsbj`)

   *(Proprietary firmware blobs are never committed to this repo.)*

3. **Inspect `focaltech_ft8203_spi` state via sysfs:**
   ```bash
   cat /sys/bus/spi/devices/spi0.0/status
   cat /sys/bus/spi/devices/spi0.0/reg_dump
   cat /sys/bus/spi/devices/spi0.0/last_packet
   ```

4. **Test with verbose logging or forced probe:**
   ```bash
   # Reload with full SPI/touch logging (debug=2 prints raw 84-byte packet hex dumps)
   sudo rmmod focaltech_ft8203_spi
   sudo modprobe focaltech_ft8203_spi debug=1

   # If boot ID detection fails, bind anyway so sysfs status/last_spi_status are readable:
   sudo modprobe focaltech_ft8203_spi force_probe=1 debug=2

   # Trigger a firmware re-download without rebooting:
   echo 1 | sudo tee /sys/bus/spi/devices/spi0.0/fw_reload
   # or pass an explicit filename under /lib/firmware/:
   echo qcom/sm6375/samsung/gta9pwifi/focaltech_ft8203_fw_dsbj.bin | sudo tee /sys/bus/spi/devices/spi0.0/fw_reload
   ```

5. **Verify raw touch events and orientation:**
   ```bash
   sudo evtest
   ```
   The screen is mounted 180° relative to landscape orientation; `/etc/udev/rules.d/92-gta9p-touchscreen.rules` applies:
   ```udev
   ENV{LIBINPUT_CALIBRATION_MATRIX}="-1 0 1 0 -1 1"
   ```
   If touch is inverted or rotated on your unit, adjust that matrix and run `sudo udevadm trigger --subsystem-match=input`.

6. **Panel module debug flags (`panel_ft8203`):**
   ```bash
   # Log safe DSI0 registers (CTRL/STATUS0/FIFO_STATUS/VID_COMP_CTRL) and backlight writes:
   echo 1 | sudo tee /sys/module/panel_ft8203/parameters/debug
   # On boot/reload, force hardware reset + full DCS init sequence instead of keeping bootloader state:
   panel_ft8203.force_init=1
   ```

---

## 3. SM-X210R / Himax HX83102J Bring-Up Checklist

1. **Check the panel string advertised by your bootloader:**
   ```bash
   grep -o 'msm_drm\.dsi_display0=[^ ]*' /proc/cmdline
   ```
   Supported HX83102J variants (auto-selected from `/chosen/bootargs` by `panel_hx83102j`):
   - `starry_hx83102j_wt_dsi_vdo_90hz_mdt` (`himax,hx83102j-starry`)
   - `starry_hx83102j_wt_dsi_vdo_90hz_mdt_agc` (`himax,hx83102j-starry-agc`)
   - `lide_hx83102j_wt_dsi_vdo_90hz_hsd` (`himax,hx83102j-lide`)

2. **Extract Himax touch firmware from your stock `vendor.img`:**
   ```bash
   ./scripts/extract-firmware.sh --vendor /path/to/vendor.img --modem /path/to/NON-HLOS.bin --out /path/to/rootfs/lib/firmware
   ```
   HX83102J is **zero-flash** — `himax_hx83102j_spi` downloads ISRAM/DSRAM firmware on every boot (using the 1 KiB binary descriptor table's `TP_CONFIG_TABLE` offset) from `/lib/firmware/qcom/sm6375/samsung/gta9pwifi/`:
   - `himax_hx83102j_fw_starry.bin` (default / `starry`)
   - `himax_hx83102j_fw_starry_agc.bin` (`starry_agc`)
   - `himax_hx83102j_fw_lide.bin` (`lide`)

   *(Proprietary firmware blobs are never committed to this repo.)*

3. **Build & install with `--panel hx83102j`:**
   ```bash
   ./scripts/build-boot-images.sh --kernel-out ./out --out ./out/boot-images --panel hx83102j --busybox /path/to/busybox-aarch64
   sudo ./scripts/install-desktop.sh --distro debian --de gnome --panel auto --user aurora
   ```

4. **Inspect `himax_hx83102j_spi` state via sysfs:**
   ```bash
   cat /sys/bus/spi/devices/spi0.0/status
   cat /sys/bus/spi/devices/spi0.0/reg_dump
   cat /sys/bus/spi/devices/spi0.0/last_packet
   ```

5. **Test with verbose logging, forced probe, or firmware reload:**
   ```bash
   sudo rmmod himax_hx83102j_spi
   sudo modprobe himax_hx83102j_spi debug=1

   # If IC ID detection (expected 0x831029) fails, stay bound for sysfs inspection:
   sudo modprobe himax_hx83102j_spi force_probe=1 debug=2

   # Re-download firmware without rebooting:
   echo 1 | sudo tee /sys/bus/spi/devices/spi0.0/fw_reload
   echo qcom/sm6375/samsung/gta9pwifi/himax_hx83102j_fw_lide.bin | sudo tee /sys/bus/spi/devices/spi0.0/fw_reload
   ```

6. **Panel module debug flags (`panel_hx83102j`):**
   ```bash
   echo 1 | sudo tee /sys/module/panel_hx83102j/parameters/debug
   # On boot/reload, force hardware reset + full DCS init sequence:
   panel_hx83102j.force_init=1
   ```

---

## 4. Bootloader (`simpledrm`) vs Native (`msm_dpu`) Register Diff

If the FT8203 or HX83102J display shows a black screen, garbled colors, or FIFO overflows under native `msm_dpu`:

1. Boot with the working `simpledrm` `vendor_boot.img` and run:
   ```bash
   sudo gta9p-diag --output /tmp/diag-simpledrm.txt
   ```
2. Boot with the native `msm_dpu` `vendor_boot.img` and run:
   ```bash
   sudo gta9p-diag --output /tmp/diag-msm.txt
   ```
3. Diff the exact hardware registers:
   ```bash
   gta9p-diag --compare /tmp/diag-simpledrm.txt /tmp/diag-msm.txt
   ```
Key registers that caught previous SM6375 DSC bugs:
- `DSI0 0x05e942a0` (`VID_COMP_CTRL`): expected `0x04b00b01` (1 compressed pkt/line via `MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT`).
- `DPU_DSC_0 0x05e81004` (`DSC0 ENC_0_0`): expected `0x0028804a` (`block_pred_enable = false`, `convert_rgb = true`).

---

## 5. Extract Stock Device Tree Nodes (`SM-X210R` Differences)

On your host PC (requires `dtc` / `device-tree-compiler`):

```bash
./scripts/gta9p-diag.sh --dump-stock-dt /path/to/stock-dtbo-or-vendor_boot.img --output /tmp/x210r-dt.txt
```

This scans the image for FDT headers, decompiles them with `dtc`, and extracts `qcom,board-id`, `qcom,msm-id`, `mdss_dsi_*`, `Panel_ft8203*`, `Panel_hx83102j*`, and `focaltech@` / `chipone_tddi@` / `himax_ts@` nodes into a compact file you can attach to GitHub.

---

## 6. USB-C SSH Recovery & `vendor_boot` Rollback

Always keep a backup of a known-working `simpledrm` `vendor_boot.img` before testing a new panel DTB:

- USB-C gadget SSH listens on `172.16.42.1`.
- If the screen is black, SSH in and restore `vendor_boot`:
  ```bash
  sudo dd if=/root/vendor_boot_simpledrm.img of=/dev/block/by-name/vendor_boot bs=4M conv=fsync && sync
  sudo reboot
  ```
- If SSH is unreachable, hold Power + Vol Up into TWRP and flash the backup `vendor_boot.img` via `adb`.
