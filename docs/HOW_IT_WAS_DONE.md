# How It Was Done: Mainline Linux Bring-Up on `SM-X210` (`gta9pwifi`)

This document records the exact engineering hurdles and solutions discovered while porting mainline **Linux 7.3.8** to the **Samsung Galaxy Tab A9+ Wi-Fi (`SM-X210` / `gta9pwifi`, Qualcomm SM6375)**.

---

## 1. Bootloader, AVB, and `vendor_boot` v4 Quirks

Samsung's ABL bootloader on SM6375 expects Android boot image v4 (`boot`, `init_boot`, `vendor_boot`) with strict layout and signing rules:

1. **Exact `vendor_boot` load addresses:**
   - `--header_version 4 --pagesize 0x1000 --base 0x00000000`
   - `--kernel_offset 0x00008000`
   - `--ramdisk_offset 0x02000000`
   - `--tags_offset 0x01e00000`
   - `--dtb_offset 0x01f00000`
   If `dtb_offset` or `ramdisk_offset` is omitted or zeroed, `mkbootimg` places them at unexpected offsets and ABL fails to boot.
2. **Mandatory `DTC_FLAGS=-@` (`__symbols__` node):**
   ABL always applies DTBO overlays before handing off to the kernel. Even with an empty DTBO (`dts/sm6375-samsung-gta9pwifi-empty.dtso`), **compiling the DTB without `DTC_FLAGS=-@` strips `__symbols__` (shrinking the DTB from ~76 KB to ~53 KB)**, causing ABL to abort into download mode. Always build with `DTC_FLAGS=-@`.
3. **AVB Hash Footers:**
   `boot.img`, `init_boot.img`, and `vendor_boot.img` are signed with `avbtool.py add_hash_footer` (`SHA256_RSA4096`) matching their partition sizes, paired with a disabled `vbmeta` (`vbmeta-disabled.img`).

---

## 2. UFS Storage & Early USB-C Recovery

- Mainline SM6375 UFS (`ufs_mem_hc: ufshc@4804000`) works using `compatible = "qcom,sm6115-ufshc", "qcom,ufshc", "jedec,ufs-2.0"`, **provided the ICE register range is NOT mapped** (`reg = <0x0 0x04804000 0x0 0x3000>`).
- The initramfs (`boot/initramfs-init`) waits for `root=LABEL=...` on `/dev/sda*` and mounts it cleanly, while `boot/setup-usb-gadget.sh` + `boot/usb-gadget.service` bring up USB-C Ethernet (`172.16.42.1/24`) for reliable SSH access even if Wi-Fi or display is down.

---

## 3. GPU Acceleration (Adreno 619 + `simpledrm`)

1. **GMU Wrapper & `gpucc-sm6375.c`:**
   - Added `gpucc_pll0_out_even` (`clk_alpha_pll_postdiv`, `post_div_table = { 0x1, 2 }`) and `gpucc_gfx3d_rcg_enable` in [`0001-clk-qcom-gpucc-sm6375-pll0-postdiv-and-rcg.patch`](../kernel/patches/0001-clk-qcom-gpucc-sm6375-pll0-postdiv-and-rcg.patch).
   - Switched Adreno 619 catalog entry to `a6xx_gmuwrapper_funcs` (removing `a619_gmu.bin` requirement) in [`0002-drm-msm-adreno-a619-gmuwrapper.patch`](../kernel/patches/0002-drm-msm-adreno-a619-gmuwrapper.patch), using `qcom/sm6375/samsung/gta9pwifi/a615_zap.mdt` for ZAP shader.
2. **Wayland / wlroots Display Quirks (`simpledrm` + `freedreno`):**
   - `WLR_DRM_NO_MODIFIERS=1` + `WLR_NO_HARDWARE_CURSORS=1` + `WLR_SCENE_DISABLE_DIRECT_SCANOUT=1` + `WLR_RENDER_NO_EXPLICIT_SYNC=1` + `WLR_SCENE_DEBUG_DAMAGE=rerender`.
   - **Important:** Do **NOT** set `WLR_EGL_NO_MODIFIERS=1`, as it breaks `dmabuf` texture uploads in Chromium/Firefox/Electron apps (causing vertical striped corruption). `WLR_SCENE_DEBUG_DAMAGE=rerender` eliminates partial-damage cursor artifacts on `simpledrm`.

---

## 4. Touchscreen (`chipone_tddi`)

- The `SM-X210` uses a **Chipone ICNL9951R TDDI** controller on `spi0` (`spi-max-frequency = <9600000>`, reset GPIO 21, IRQ GPIO 22 `IRQ_TYPE_EDGE_FALLING`, resolution `1920x1200`).
- Ported the Chipone TDDI SPI driver (`kernel/drivers/chipone_tddi/`) to Linux 7.3.8 APIs and configured MangoWC in landscape (`rr:3`, `scale:1.25`).

---

## 5. Wi-Fi (`ath10k_snoc` / WCN3990)

- Enabled `remoteproc_mss` (`modem.mdt`) and `&wifi` (`vdd-0.8-cx-mx`, `vdd-1.8-xo`, `vdd-1.3-rfa`, `vdd-3.3-ch0`, `vdd-3.3-ch1`) in `sm6375-samsung-gta9pwifi.dts`.
- Requires Qualcomm userspace daemons (`qrtr-ns`, `pd-mapper`, `tqftpserv`, `rmtfs`) and stock `wlanmdsp.mbn` + `board.bin` in `/lib/firmware/`.

---

## 6. Quad Speakers (FourSemi FS1958 + LPASS `SECONDARY_TDM`)

Bringing up the quad FS1958 smart-PA amplifiers (`i2c10` addresses `0x34`, `0x35`, `0x36`, `0x37`, reset GPIO 43 hogged high) required solving four separate layers:

1. **Codec Driver (`kernel/drivers/fs1958/fs1958.c`):**
   - Wrote a clean ASoC codec driver parsing stock `fs1958.fsm` (`INIT` and `SCENE` register tables, slot mappings `0x1a = 0x0000/0x0011/0x0022/0x0033` across `0x37/0x36/0x34/0x35`) and matching stock `fs19xx_dlkm.ko` startup/shutdown/volume sequences.
2. **LPASS LPI Pinmux (`0x0a7c0000`):**
   - Extracted from stock DTBO: `SECONDARY_TDM` uses **LPASS LPI TLMM** (`qcom,sm6115-lpass-lpi-pinctrl` at `0x0a7c0000`, slew `0x0a950000`), muxing `gpio10` (`i2s2_clk`), `gpio11` (`i2s2_ws`), `gpio12` & `gpio13` (`i2s2_data`). Without this, BCLK/WS never reach the amps.
3. **Machine Driver (`0003-asoc-qcom-sm8250-gta9pwifi-sec-tdm.patch`):**
   - Configured `SECONDARY_TDM_RX_0` for 4 channels, 32-bit slots, `DSP_A`, 6.144 MHz BCLK (`Q6AFE_LPASS_CLK_ID_SEC_TDM_IBIT`), and channel map `{0, 4, 8, 12}`.
4. **Mainline `q6afe` Fixes (`0004-asoc-qdsp6-q6afe-tdm-group-lane-slot-v2.patch`):**
   Even with LPI pinmux locking the FS1958 PLLs (`reg 0x00 = 0x0042`), audio was silent until we reverse-engineered stock `q6_dlkm.ko` & `platform_dlkm.ko` and fixed three omissions in mainline `q6afe`:
   - **Control fields dropped:** `q6afe-dai.c` parsed `qcom,tdm-data-out`, `qcom,tdm-invert-sync`, and `qcom,tdm-data-delay` (`= 1`) from DT but never copied them into `q6afe_tdm_cfg` / `afe_param_id_tdm_cfg`.
   - **Group Device & Lane Mask (`AFE_MODULE_GROUP_DEVICE = 0x10254`):** Stock ADSP requires `AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG` (`0x1029E`, group `0x9110`), `AFE_PARAM_ID_GROUP_DEVICE_TDM_LANE_CFG` (`0x102C1`, `lane_mask = 0x0001` for `SD0`), and `AFE_PARAM_ID_GROUP_DEVICE_ENABLE` (`0x10256`, `enable = 1`) before starting `SECONDARY_TDM_RX_0` (and `enable = 0` on stop).
   - **Slot Mapping v2:** For AFE service API > 2 (`api_ver = 10` on SM6375), ADSP expects the 76-byte `afe_param_id_slot_mapping_cfg_v2` (`minor_version = 2`, 32 `u16` slots) instead of the 28-byte v1 struct.

---

## 7. Battery Fuel Gauge (`cw2217_battery`)

- Stock DTBO revealed a **CellWise CW2217/CW221X** fuel gauge at `0x64` on `qupv3_se8_i2c` (`i2c8` at `0x04c88000`, `gpio19`/`gpio20`).
- Wrote a strictly **read-only** `power_supply` driver (`kernel/drivers/cw2217_battery/cw2217_battery.c`) reading `CHIP_ID` (`0x00`), `VCELL` (`0x02..0x03`, `312.5 uV/LSB`), `SOC` (`0x04`), `TEMP` (`0x06`), and `CURRENT` (`0x0E..0x0F`, `52.4 uA/LSB`) without touching profile or reset registers.

---

## 8. Touch-First Wayland Desktop (MangoWC + Waybar + Fuzzel + wvkbd)

- **MangoWC `0.19.15`** (`desktop/mango-patches/0001-mango-0.19.15-touch-and-osk-popup.patch`):
  - `src/input/touch.c`: Added touch tap-to-focus, 3-finger swipe gestures (left/right window focus, up/down workspace overview), and safe destroy-listener cleanup.
  - `src/manage/layer.c`: Allowed initialized `wlr_layer_surface_v1` parent popups before `parent->mapped` so `wvkbd-mobintl` receives `xdg_surface.configure` instead of `popup_done`.
- **Waybar & Volume Cap:**
  - Icon-only touch-friendly bar with app launcher (`fuzzel`), overview, close window, clock, OSK toggle (`wvkbd-mobintl`), volume percentage (capped at `100%` via `wpctl set-volume -l 1.0` in both Waybar and MangoWC hardware keybinds), battery percentage (`cw2217`), Wi-Fi (`nm-connection-editor`), and a `fuzzel --dmenu` power confirmation menu.
