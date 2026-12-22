#!/usr/bin/env bash
set -euo pipefail

# Extract proprietary firmware blobs for Samsung Galaxy Tab A9+ Wi-Fi (SM-X210)
# from the user's own stock vendor.img and modem (NON-HLOS.bin) images.

usage() {
  cat << 'EOF'
Usage: extract-firmware.sh --vendor <vendor.img> --modem <NON-HLOS.bin> --out <firmware_dir>

Options:
  --vendor <path>   Path to stock vendor.img (EROFS or ext4)
  --modem  <path>   Path to stock modem image (NON-HLOS.bin / FAT32)
  --out    <dir>    Target firmware directory (e.g. /mnt/rootfs/lib/firmware)
  -h, --help        Show this help
EOF
}

VENDOR_IMG=""
MODEM_IMG=""
OUT_DIR=""

while [ $# -gt 0 ]; do
  case "$1" in
    --vendor) VENDOR_IMG="$2"; shift 2 ;;
    --modem)  MODEM_IMG="$2"; shift 2 ;;
    --out)    OUT_DIR="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

if [ -z "$VENDOR_IMG" ] || [ -z "$MODEM_IMG" ] || [ -z "$OUT_DIR" ]; then
  usage; exit 1
fi

GTA9P_FW="$OUT_DIR/qcom/sm6375/samsung/gta9pwifi"
ATH_FW="$OUT_DIR/ath10k/WCN3990/hw1.0"
mkdir -p "$GTA9P_FW" "$ATH_FW"

WORK="$(mktemp -d)"
trap 'umount "$WORK/vendor" 2>/dev/null || true; umount "$WORK/modem" 2>/dev/null || true; rm -rf "$WORK"' EXIT

echo "[1/2] Extracting vendor firmware (ADSP, ZAP, FS1958, WCN3990 board.bin)..."
if command -v dump.erofs >/dev/null 2>&1; then
  # Extract fs1958.fsm, FocalTech FT8203, and Himax HX83102J firmware files via dump.erofs
  for f in /firmware/fs1958.fsm /etc/firmware/fs1958.fsm; do
    if dump.erofs --cat --path="$f" "$VENDOR_IMG" > "$GTA9P_FW/fs1958.fsm" 2>/dev/null && [ -s "$GTA9P_FW/fs1958.fsm" ]; then
      break
    fi
    rm -f "$GTA9P_FW/fs1958.fsm"
  done
  for path in /firmware/image /firmware /etc/firmware; do
    if dump.erofs --ls --path="$path" "$VENDOR_IMG" >/dev/null 2>&1; then
      while read -r _ _ name; do
        case "$name" in
          adsp.*|a615_zap.*|wlanmdsp.mbn|adspr.jsn|adsps.jsn|adspua.jsn|focaltech_ft8203_fw_*.bin|himax_hx83102j_fw_*.bin)
            dump.erofs --cat --path="$path/$name" "$VENDOR_IMG" > "$GTA9P_FW/$name"
            ;;
          bdwlan*|board.bin)
            dump.erofs --cat --path="$path/$name" "$VENDOR_IMG" > "$ATH_FW/board.bin"
            ;;
        esac
      done < <(dump.erofs --ls --path="$path" "$VENDOR_IMG" | awk 'NR>1 && NF>=3 {print $1, $2, $3}')
    fi
  done
else
  mkdir -p "$WORK/vendor"
  mount -o ro,loop "$VENDOR_IMG" "$WORK/vendor"
  find "$WORK/vendor" -type f \( -name "adsp.*" -o -name "a615_zap.*" -o -name "wlanmdsp.mbn" -o -name "fs1958.fsm" -o -name "adspr.jsn" -o -name "adsps.jsn" -o -name "adspua.jsn" -o -name "focaltech_ft8203_fw_*.bin" -o -name "himax_hx83102j_fw_*.bin" \) \
    -exec cp -v {} "$GTA9P_FW/" \;
  find "$WORK/vendor" -type f \( -name "board.bin" -o -name "bdwlan.bin" \) -exec cp -v {} "$ATH_FW/board.bin" \;
  umount "$WORK/vendor"
fi

echo "[2/2] Extracting modem firmware (modem.mdt/b*, *.jsn)..."
if command -v mcopy >/dev/null 2>&1; then
  mkdir -p "$WORK/modem_extract"
  mcopy -i "$MODEM_IMG" -s ::/image/* "$WORK/modem_extract/" 2>/dev/null || true
  find "$WORK/modem_extract" -type f \( -name "modem.*" -o -name "modemr.jsn" -o -name "modemuw.jsn" -o -name "wlanmdsp.mbn" -o -name "adsp.*" -o -name "a615_zap.*" \) \
    -exec cp -v {} "$GTA9P_FW/" \;
else
  mkdir -p "$WORK/modem"
  mount -o ro,loop "$MODEM_IMG" "$WORK/modem"
  find "$WORK/modem" -type f \( -name "modem.*" -o -name "modemr.jsn" -o -name "modemuw.jsn" -o -name "wlanmdsp.mbn" -o -name "adsp.*" -o -name "a615_zap.*" \) \
    -exec cp -v {} "$GTA9P_FW/" \;
  umount "$WORK/modem"
fi

echo "Done. Firmware extracted to:"
echo "  $GTA9P_FW"
echo "  $ATH_FW"
