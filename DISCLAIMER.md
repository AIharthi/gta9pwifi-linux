# Disclaimer & Safety Warning

**READ CAREFULLY BEFORE PROCEEDING.**

## 1. Warranty, Knox, and Bricking Risk
- Unlocking the bootloader on the Samsung Galaxy Tab A9+ Wi-Fi (`SM-X210` / `gta9pwifi`) **permanently trips the Samsung Knox e-fuse (`WARRANTY VOID: 0x1`)**. This cannot be reversed even by relocking the bootloader or flashing stock firmware.
- Unlocking the bootloader **wipes all user data** on the device.
- Flashing custom `boot`, `init_boot`, `vendor_boot`, `dtbo`, or `vbmeta` images carries an inherent risk of **soft-bricking or hard-bricking** your tablet if done incorrectly.
- You are solely responsible for any damage, data loss, or voided warranty resulting from using the code, scripts, device trees, or documentation in this repository.

## 2. Boot Image & Flashing Safety
- Samsung's ABL bootloader on `SM-X210` requires:
  - `vendor_boot` header **v4** with exact load addresses (`--base 0x00000000 --kernel_offset 0x00008000 --ramdisk_offset 0x02000000 --tags_offset 0x01e00000 --dtb_offset 0x01f00000`) and a valid AVB `SHA256_RSA4096` hash footer.
  - Device Tree Blobs (`*.dtb`) compiled **with `DTC_FLAGS=-@`** so the `__symbols__` node is preserved. Compiling without `-@` omits `__symbols__`, causing ABL DTBO overlay application to fail and dropping the device into download mode.
- Always verify every generated image with `unpack_bootimg.py` and `avbtool.py info_image` before flashing, and keep a known-working TWRP recovery image and Odin backup handy.

## 3. Dangerous Debugfs Nodes (Hardware / Stability Warning)
- **DO NOT** read `/sys/kernel/debug/regmap/5990000.clock-controller/registers` — this triggers an unclocked bus fault / system hang on SM6375.
- **DO NOT** read `/sys/bus/spi/devices/spi0.0/misc/diffdata` or write to `debug_spi` on the Chipone TDDI touchscreen driver during normal operation.

## 4. Proprietary Firmware & Trademarks
- This repository **does NOT redistribute** any proprietary Qualcomm, Samsung, FourSemi, or Atheros firmware blobs (`adsp.*`, `modem.*`, `a615_zap.*`, `wlanmdsp.mbn`, `board.bin`, `fs1958.fsm`, `*.jsn`).
- You must extract those files from **your own device's stock firmware** using [`scripts/extract-firmware.sh`](scripts/extract-firmware.sh).
- "Samsung", "Galaxy Tab A9+", "Qualcomm", "Snapdragon", "Adreno", "FourSemi", "CellWise", "Chipone", and "Debian" are trademarks of their respective owners. This project is an independent community port and is not affiliated with or endorsed by any of those companies.

## 5. License & No Warranty
All original scripts, device tree additions, kernel patches, and driver sources in this repository are provided **"AS IS"**, without warranty of any kind, express or implied, under the terms of the GNU General Public License v2.0 ([`LICENSE`](LICENSE)).
