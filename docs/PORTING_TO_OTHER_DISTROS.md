# Porting `gta9pwifi-linux` to Other Linux Distributions

Everything needed to run this port on **Arch Linux ARM**, **postmarketOS / Alpine Linux**, **Fedora**, **Ubuntu**, **NixOS**, or any custom `arm64` rootfs is self-contained in this repository.

---

## 1. Boot Chain Contract (Distro-Independent)

Samsung's ABL bootloader boots `boot` + `init_boot` + `vendor_boot` (all Android boot image v4, AVB `SHA256_RSA4096` signed). Regardless of distro:

1. **Kernel + DTB:**
   - Build Linux 7.3.8 (`arm64`) with `kernel/config/gta9pwifi.config`, `kernel/patches/*.patch`, and `dts/sm6375-samsung-gta9pwifi.dts`.
   - **CRITICAL:** Compile the DTB with `DTC_FLAGS=-@` (`__symbols__` must exist).
   - Build the out-of-tree modules against that kernel tree:
     - `kernel/drivers/panel_icnl9951r` -> `panel_icnl9951r.ko` (or `panel_ft8203.ko` / `panel_hx83102j.ko` for SM-X210R)
     - `kernel/drivers/chipone_tddi` -> `chipone_tddi.ko` (or `focaltech_ft8203_spi.ko` / `himax_hx83102j_spi.ko` for SM-X210R)
     - `kernel/drivers/fs1958` -> `snd-soc-fs1958.ko`
     - `kernel/drivers/cw2217_battery` -> `cw2217_battery.ko`
2. **Boot Images:**
   - Use `./scripts/build-boot-images.sh --root-label <YOUR_ROOT_LABEL>` (or edit `root=LABEL=...` in `vendor_boot` cmdline).
   - For SM-X210R variants, pass `--panel ft8203` or `--panel hx83102j`.
   - Your distro's rootfs partition on UFS (`sda*` or GPT `userdata`) must have that filesystem label (or use `root=PARTUUID=...`).
   - If you use your distro's own initramfs instead of `boot/initramfs-init`, ensure it includes `ufs_qcom`, `phy_qcom_qmp_ufs`, `ext4` (or your rootfs FS), and `simpledrm`.

---

## 2. Required Kernel Modules

Ensure your distro's `/lib/modules/<kver>/` (and `depmod -a`) includes and auto-loads:

- **Display / GPU:** `dispcc-sm6375`, `panel_icnl9951r` (or `panel_ft8203` / `panel_hx83102j`), `msm`, `gpucc_sm6375`, `qcom_gmu` / `adreno`
- **Touchscreen:** `chipone_tddi` (or `focaltech_ft8203_spi` / `himax_hx83102j_spi`)
- **Wi-Fi & Remoteproc:** `qcom_q6v5_pas`, `qrtr`, `qrtr_smd`, `ath10k_snoc`
- **Audio:** `pinctrl_sm6115_lpass_lpi`, `q6core`, `q6afe`, `q6afe_dai`, `q6afe_clocks`, `q6adm`, `q6asm`, `q6asm_dai`, `q6routing`, `snd_soc_sm8250`, `snd_soc_fs1958`
- **Battery:** `cw2217_battery`
- **USB-C Gadget (optional recovery):** `libcomposite`, `usb_f_rndis` / `usb_f_ecm` / `u_ether`

---

## 3. Proprietary Firmware Tree

Extract from your own tablet's stock `vendor.img` and `NON-HLOS.bin` (`modem`) using:
```bash
./scripts/extract-firmware.sh --vendor /path/to/vendor.img --modem /path/to/NON-HLOS.bin --out /mnt/rootfs/lib/firmware
```
Target layout inside `/lib/firmware/`:
- `/lib/firmware/qcom/sm6375/samsung/gta9pwifi/`
  - `adsp.mdt`, `adsp.b00..b34`, `adspr.jsn`, `adsps.jsn`, `adspua.jsn`
  - `modem.mdt`, `modem.b00..b34`, `modemr.jsn`, `modemuw.jsn`
  - `a615_zap.mdt`, `a615_zap.b00..b02`
  - `wlanmdsp.mbn`
  - `fs1958.fsm`
  - `focaltech_ft8203_fw_*.bin` (SM-X210R FT8203 variants only)
  - `himax_hx83102j_fw_*.bin` (SM-X210R Himax HX83102J variants only: `starry`, `starry_agc`, `lide`)
- `/lib/firmware/ath10k/WCN3990/hw1.0/`
  - `board.bin`, `firmware-5.bin` (if present in linux-firmware)

---

## 4. Required Userspace Qualcomm Services

Wi-Fi (`ath10k_snoc` + `remoteproc_mss`) and ADSP audio depend on Qualcomm's userspace QRTR/PDS/TFTP/RMTFS stack:

- `qrtr-ns`
- `pd-mapper`
- `tqftpserv`
- `rmtfs`

### Distro Package Equivalents

| Component | Debian / Ubuntu | Arch Linux ARM | postmarketOS / Alpine | Fedora |
| --- | --- | --- | --- | --- |
| **Qualcomm daemons** | `qrtr-tools`, `pd-mapper`, `tqftpserv`, `rmtfs` | `qrtr`, `pd-mapper`, `tqftpserv`, `rmtfs` (AUR / ALARM) | `qrtr`, `pd-mapper`, `tqftpserv`, `rmtfs` | `qrtr`, `pd-mapper`, `tqftpserv`, `rmtfs` (COPR / source) |
| **Audio** | `pipewire`, `wireplumber`, `pipewire-pulse`, `alsa-utils` | `pipewire`, `wireplumber`, `pipewire-pulse`, `alsa-utils` | `pipewire`, `wireplumber`, `pipewire-pulse`, `alsa-utils` | `pipewire`, `wireplumber`, `pipewire-pulseaudio`, `alsa-utils` |
| **Network** | `network-manager`, `network-manager-gnome` | `networkmanager`, `network-manager-applet` | `networkmanager`, `network-manager-applet` | `NetworkManager`, `nm-connection-editor` |
| **Desktop** | `waybar`, `fuzzel`, `swaybg`, `sddm`, `fonts-font-awesome` | `waybar`, `fuzzel`, `swaybg`, `sddm`, `ttf-font-awesome` | `waybar`, `fuzzel`, `swaybg`, `greetd`/`tinydm`, `font-awesome` | `waybar`, `fuzzel`, `swaybg`, `sddm`, `fontawesome-fonts` |
| **OSK (`wvkbd`)** | Build `wvkbd-mobintl` from source (or `wvkbd` pkg) | `wvkbd` (AUR) | `wvkbd` | Build `wvkbd-mobintl` from source |

> **postmarketOS / Alpine note:** Use `openrc` services for `qrtr-ns`, `pd-mapper`, `tqftpserv`, `rmtfs`, `networkmanager`, and `bluetoothd` (optional), and package `kernel/patches/*.patch` + `dts/sm6375-samsung-gta9pwifi.dts` in your `linux-postmarketos-qcom-sm6375` (or custom `linux-gta9pwifi`) `APKBUILD`, passing `DTC_FLAGS=-@` during `make dtbs`.

---

## 5. Audio Mixer & Volume Setup

On every boot (via `alsa-restore.service` / `alsactl store` once configured):
```bash
amixer -c 0 sset 'SEC_TDM_RX_0 Audio Mixer MultiMedia1' on
alsactl store
```
To keep speakers from distorting above 100%, always pass `-l 1.0` to `wpctl set-volume` (already configured in `desktop/mango/config.conf` and `desktop/waybar/config.jsonc`).

---

## 6. Wayland / Display Quirks

Any wlroots-based compositor (`MangoWC`, `Sway`, `Wayfire`, `Labwc`) should be launched with the environment in `desktop/mango-session`:
```sh
export WLR_NO_HARDWARE_CURSORS=1
export WLR_DRM_NO_MODIFIERS=1
export WLR_SCENE_DISABLE_DIRECT_SCANOUT=1
export WLR_RENDER_NO_EXPLICIT_SYNC=1
export WLR_SCENE_DEBUG_DAMAGE=rerender
```
Display panel orientation is portrait (`1200x1920`) in `simpledrm`; rotate `270°` (`transform 270` / `rr:3`) and set `scale 1.25` for comfortable touch targets.
