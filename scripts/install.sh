#!/usr/bin/env bash
set -euo pipefail

# Guided end-to-end installer for Mainline Linux on Samsung Galaxy Tab A9+ Wi-Fi (SM-X210)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

ACCEPT_DISCLAIMER=0
VENDOR_IMG=""
MODEM_IMG=""
ROOT_LABEL="DEBIAN_ROOT"
PANEL="icnl9951r"
HEADER_VER="4"
FLASH=0

usage() {
  cat << 'EOF'
Usage: install.sh [options]

Options:
  --accept-disclaimer     Acknowledge DISCLAIMER.md without prompting
  --vendor <vendor.img>   Stock vendor.img for firmware extraction
  --modem  <NON-HLOS.bin> Stock modem image for firmware extraction
  --panel <type>          Panel DTB variant: icnl9951r (default), ft8203, or hx83102j (SM-X210R)
  --header-version <v>    Android boot header version: 4 (default) or 3 (One UI 7)
  --root-label <label>    Root partition filesystem label (default: DEBIAN_ROOT)
  --flash                 Flash built boot images to tablet via TWRP ADB (with confirmation)
  -h, --help              Show this help
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --accept-disclaimer) ACCEPT_DISCLAIMER=1; shift ;;
    --vendor)            VENDOR_IMG="$2"; shift 2 ;;
    --modem)             MODEM_IMG="$2"; shift 2 ;;
    --panel)             PANEL="$2"; shift 2 ;;
    --header-version)    HEADER_VER="$2"; shift 2 ;;
    --root-label)        ROOT_LABEL="$2"; shift 2 ;;
    --flash)             FLASH=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

echo "=================================================================="
echo " Mainline Linux Installer - Samsung Galaxy Tab A9+ Wi-Fi (SM-X210)"
echo "=================================================================="
echo "Please read $REPO_DIR/DISCLAIMER.md before continuing."
echo "Unlocking the bootloader permanently trips Knox (0x1) and wipes data."
echo

if [ "$ACCEPT_DISCLAIMER" -ne 1 ]; then
  read -rp "Type YES to accept the disclaimer and continue: " ans
  if [ "$ans" != "YES" ]; then
    echo "Aborted."
    exit 1
  fi
fi

if [ -n "$VENDOR_IMG" ] && [ -n "$MODEM_IMG" ]; then
  "$SCRIPT_DIR/extract-firmware.sh" --vendor "$VENDOR_IMG" --modem "$MODEM_IMG" --out "$REPO_DIR/out/firmware"
else
  echo "Skipping firmware extraction (--vendor / --modem not provided)."
fi

"$SCRIPT_DIR/build-kernel.sh" --out "$REPO_DIR/out"
"$SCRIPT_DIR/build-boot-images.sh" \
  --kernel-out "$REPO_DIR/out" \
  --out "$REPO_DIR/out/boot-images" \
  --root-label "$ROOT_LABEL" \
  --panel "$PANEL" \
  --header-version "$HEADER_VER"

if [ "$FLASH" -eq 1 ]; then
  command -v adb >/dev/null 2>&1 || { echo "adb not found in PATH" >&2; exit 1; }
  echo
  echo "Ready to flash boot images (header_version=$HEADER_VER, panel=$PANEL) via TWRP ADB."
  adb devices -l
  read -rp "Type FLASH to write partitions to the connected tablet: " confirm
  if [ "$confirm" != "FLASH" ]; then
    echo "Flashing cancelled."
    exit 0
  fi
  PARTS=( boot vendor_boot )
  [ "$HEADER_VER" -eq 4 ] && PARTS+=( init_boot )
  for part in "${PARTS[@]}"; do
    adb push "$REPO_DIR/out/boot-images/${part}.img" "/tmp/${part}.img"
    adb shell "dd if=/tmp/${part}.img of=/dev/block/by-name/${part} bs=4M conv=fsync && rm -f /tmp/${part}.img"
  done
  adb push "$REPO_DIR/out/boot-images/dtbo-empty.img" /tmp/dtbo.img
  adb shell "dd if=/tmp/dtbo.img of=/dev/block/by-name/dtbo bs=4M conv=fsync && rm -f /tmp/dtbo.img"
  adb push "$REPO_DIR/out/boot-images/vbmeta-disabled.img" /tmp/vbmeta.img
  adb shell "dd if=/tmp/vbmeta.img of=/dev/block/by-name/vbmeta bs=4096 conv=fsync && rm -f /tmp/vbmeta.img && sync"
  echo "Flashed! Rebooting tablet..."
  adb reboot
fi

echo "Done! Next: copy out/modules/lib/modules/* and out/firmware/* to your rootfs, and run scripts/install-desktop.sh on the tablet."
