#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

KERNEL_OUT="$REPO_DIR/out"
OUT_DIR="$REPO_DIR/out/boot-images"
ROOT_LABEL="DEBIAN_ROOT"
AVB_KEY=""
MKBOOTIMG_BIN="${MKBOOTIMG_BIN:-mkbootimg}"
UNPACK_BIN="${UNPACK_BIN:-unpack_bootimg}"
AVBTOOL_BIN="${AVBTOOL_BIN:-avbtool}"

usage() {
  cat << 'EOF'
Usage: build-boot-images.sh [options]

Options:
  --kernel-out <dir>   Directory containing Image & sm6375-samsung-gta9pwifi.dtb (default: ./out)
  --out <dir>          Output directory for boot images (default: ./out/boot-images)
  --root-label <lbl>   Root filesystem label for cmdline/initramfs (default: DEBIAN_ROOT)
  --avb-key <pem>      RSA4096 PEM key for AVB signing (auto-generated in --out if omitted)
  -h, --help           Show this help
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --kernel-out) KERNEL_OUT="$2"; shift 2 ;;
    --out)        OUT_DIR="$2"; shift 2 ;;
    --root-label) ROOT_LABEL="$2"; shift 2 ;;
    --avb-key)    AVB_KEY="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

mkdir -p "$OUT_DIR"

if [ -z "$AVB_KEY" ]; then
  AVB_KEY="$OUT_DIR/avb_testkey.pem"
  if [ ! -f "$AVB_KEY" ]; then
    echo "Generating local RSA4096 AVB test key at $AVB_KEY..."
    openssl genrsa -out "$AVB_KEY" 4096
  fi
fi

IMAGE="$KERNEL_OUT/Image"
DTB="$KERNEL_OUT/sm6375-samsung-gta9pwifi.dtb"
test -f "$IMAGE" || { echo "Missing $IMAGE" >&2; exit 1; }
test -f "$DTB"   || { echo "Missing $DTB" >&2; exit 1; }

if ! strings "$DTB" | grep -q "__symbols__"; then
  echo "ERROR: $DTB lacks __symbols__. Rebuild DTB with DTC_FLAGS=-@." >&2
  exit 1
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "[1/5] Building initramfs..."
mkdir -p "$WORK/initramfs"/{bin,dev,etc,lib,mnt,proc,root,sbin,sys,usr/bin,usr/sbin}
cp "$REPO_DIR/boot/initramfs-init" "$WORK/initramfs/init"
chmod +x "$WORK/initramfs/init"
if command -v busybox >/dev/null 2>&1; then
  cp "$(command -v busybox)" "$WORK/initramfs/bin/busybox"
  for cmd in sh ash mount umount mkdir mknod sleep cat grep ls switch_root blkid findfs; do
    ln -sf busybox "$WORK/initramfs/bin/$cmd"
  done
fi
(cd "$WORK/initramfs" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$WORK/initramfs.cpio.gz")

echo "[2/5] Building boot.img (v4, 100663296 bytes)..."
"$MKBOOTIMG_BIN" \
  --header_version 4 \
  --kernel "$IMAGE" \
  --os_version 14.0.0 \
  --os_patch_level 2024-01 \
  -o "$OUT_DIR/boot.img"
"$AVBTOOL_BIN" add_hash_footer \
  --image "$OUT_DIR/boot.img" \
  --partition_size 100663296 \
  --partition_name boot \
  --key "$AVB_KEY" \
  --algorithm SHA256_RSA4096

echo "[3/5] Building init_boot.img (v4, 8388608 bytes)..."
"$MKBOOTIMG_BIN" \
  --header_version 4 \
  --ramdisk "$WORK/initramfs.cpio.gz" \
  -o "$OUT_DIR/init_boot.img"
"$AVBTOOL_BIN" add_hash_footer \
  --image "$OUT_DIR/init_boot.img" \
  --partition_size 8388608 \
  --partition_name init_boot \
  --key "$AVB_KEY" \
  --algorithm SHA256_RSA4096

echo "[4/5] Building vendor_boot.img (v4, exact SM6375 offsets, 100663296 bytes)..."
printf "buildvariant=userdebug\n" > "$WORK/bootconfig"
printf "androidboot.hardware=qcom\n" > "$WORK/vendor_ramdisk00"
"$MKBOOTIMG_BIN" \
  --header_version 4 \
  --pagesize 0x1000 \
  --base 0x00000000 \
  --kernel_offset 0x00008000 \
  --ramdisk_offset 0x02000000 \
  --tags_offset 0x01e00000 \
  --dtb_offset 0x01f00000 \
  --vendor_cmdline "console=null console=tty0 fbcon=font:TER16x32 arm-smmu.disable_bypass=0 clk_ignore_unused pd_ignore_unused loglevel=7 bootconfig root=LABEL=${ROOT_LABEL} rw" \
  --dtb "$DTB" \
  --vendor_ramdisk "$WORK/vendor_ramdisk00" \
  --vendor_bootconfig "$WORK/bootconfig" \
  --vendor_boot "$OUT_DIR/vendor_boot.img"
"$AVBTOOL_BIN" add_hash_footer \
  --image "$OUT_DIR/vendor_boot.img" \
  --partition_size 100663296 \
  --partition_name vendor_boot \
  --key "$AVB_KEY" \
  --algorithm SHA256_RSA4096

echo "[5/5] Building dtbo-empty.img and vbmeta-disabled.img..."
dtc -@ -I dts -O dtb -o "$WORK/empty.dtbo" "$REPO_DIR/dts/sm6375-samsung-gta9pwifi-empty.dtso"
python3 "$REPO_DIR/boot/mkdtbo.py" "$WORK/empty.dtbo" "$OUT_DIR/dtbo-empty.img"
truncate -s 8388608 "$OUT_DIR/dtbo-empty.img"
"$AVBTOOL_BIN" make_vbmeta_image --flags 2 --padding_size 4096 --output "$OUT_DIR/vbmeta-disabled.img"

echo "=== Verifying vendor_boot.img ==="
"$UNPACK_BIN" --boot_img "$OUT_DIR/vendor_boot.img" --out "$WORK/chk" | grep -E "load address|dtb|size"
"$AVBTOOL_BIN" info_image --image "$OUT_DIR/vendor_boot.img" | head -n 14
echo "All boot images built and verified in $OUT_DIR"
