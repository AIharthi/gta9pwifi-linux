#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

KVER="7.3.8"
KURL="https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-${KVER}.tar.xz"
WORK_DIR="$REPO_DIR/work"
OUT_DIR="$REPO_DIR/out"
JOBS="$(nproc)"
USE_LLVM=1

usage() {
  cat << 'EOF'
Usage: build-kernel.sh [options]

Options:
  --work <dir>     Working directory for kernel source/build (default: ./work)
  --out <dir>      Output directory for Image, DTB, and modules (default: ./out)
  --gcc            Use aarch64-linux-gnu-gcc instead of LLVM=1
  -j <jobs>        Parallel build jobs (default: nproc)
  -h, --help       Show this help
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --work) WORK_DIR="$2"; shift 2 ;;
    --out)  OUT_DIR="$2"; shift 2 ;;
    --gcc)  USE_LLVM=0; shift ;;
    -j)     JOBS="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

mkdir -p "$WORK_DIR" "$OUT_DIR/modules"
KSRC="$WORK_DIR/linux-${KVER}"
KBUILD="$WORK_DIR/build-kernel"

if [ ! -d "$KSRC" ]; then
  TARBALL="$WORK_DIR/linux-${KVER}.tar.xz"
  if [ ! -f "$TARBALL" ]; then
    echo "Downloading Linux ${KVER}..."
    curl -fL "$KURL" -o "$TARBALL"
  fi
  echo "Extracting Linux ${KVER}..."
  tar -xJf "$TARBALL" -C "$WORK_DIR"
  echo "Applying gta9pwifi patches..."
  for p in "$REPO_DIR/kernel/patches/"*.patch; do
    echo "  Applying $(basename "$p")"
    patch -d "$KSRC" -p1 < "$p"
  done
fi

cp "$REPO_DIR/dts/sm6375-samsung-gta9pwifi.dts" "$KSRC/arch/arm64/boot/dts/qcom/sm6375-samsung-gta9pwifi.dts"
cp "$REPO_DIR/dts/sm6375-samsung-gta9pwifi-ft8203.dts" "$KSRC/arch/arm64/boot/dts/qcom/sm6375-samsung-gta9pwifi-ft8203.dts"
cp "$REPO_DIR/dts/sm6375-samsung-gta9pwifi-hx83102j.dts" "$KSRC/arch/arm64/boot/dts/qcom/sm6375-samsung-gta9pwifi-hx83102j.dts"
cp "$REPO_DIR/dts/sm6375-samsung-gta9pwifi-empty.dtso" "$KSRC/arch/arm64/boot/dts/qcom/sm6375-samsung-gta9pwifi-empty.dtso"

MAKE_ARGS=( -C "$KSRC" "O=$KBUILD" ARCH=arm64 "-j${JOBS}" )
if [ "$USE_LLVM" -eq 1 ]; then
  MAKE_ARGS+=( LLVM=1 )
else
  MAKE_ARGS+=( CROSS_COMPILE=aarch64-linux-gnu- )
fi

echo "Configuring kernel..."
make "${MAKE_ARGS[@]}" defconfig
"$KSRC/scripts/kconfig/merge_config.sh" -m -O "$KBUILD" "$KBUILD/.config" "$REPO_DIR/kernel/config/gta9pwifi.config"
make "${MAKE_ARGS[@]}" olddefconfig

echo "Building Image, modules, and DTBs (ICNL9951R + FT8203 + HX83102J, DTC_FLAGS=-@)..."
make "${MAKE_ARGS[@]}" DTC_FLAGS=-@ Image modules \
  qcom/sm6375-samsung-gta9pwifi.dtb \
  qcom/sm6375-samsung-gta9pwifi-ft8203.dtb \
  qcom/sm6375-samsung-gta9pwifi-hx83102j.dtb

DTB_OUT="$KBUILD/arch/arm64/boot/dts/qcom/sm6375-samsung-gta9pwifi.dtb"
DTB_FT8203_OUT="$KBUILD/arch/arm64/boot/dts/qcom/sm6375-samsung-gta9pwifi-ft8203.dtb"
DTB_HX83102J_OUT="$KBUILD/arch/arm64/boot/dts/qcom/sm6375-samsung-gta9pwifi-hx83102j.dtb"
for dtb_file in "$DTB_OUT" "$DTB_FT8203_OUT" "$DTB_HX83102J_OUT"; do
  if ! strings "$dtb_file" | grep -q "__symbols__"; then
    echo "ERROR: Built DTB $dtb_file is missing __symbols__! Samsung ABL requires DTC_FLAGS=-@." >&2
    exit 1
  fi
done

cp "$KBUILD/arch/arm64/boot/Image" "$OUT_DIR/Image"
cp "$DTB_OUT" "$OUT_DIR/sm6375-samsung-gta9pwifi.dtb"
cp "$DTB_FT8203_OUT" "$OUT_DIR/sm6375-samsung-gta9pwifi-ft8203.dtb"
cp "$DTB_HX83102J_OUT" "$OUT_DIR/sm6375-samsung-gta9pwifi-hx83102j.dtb"

echo "Installing in-tree modules to $OUT_DIR/modules..."
make "${MAKE_ARGS[@]}" INSTALL_MOD_PATH="$OUT_DIR/modules" modules_install

echo "Building out-of-tree drivers (chipone_tddi, focaltech_ft8203, himax_hx83102j, fs1958, cw2217_battery, panel_icnl9951r, panel_ft8203, panel_hx83102j, gta9p_dsi_bl)..."
for drv in chipone_tddi focaltech_ft8203 himax_hx83102j fs1958 cw2217_battery panel_icnl9951r panel_ft8203 panel_hx83102j gta9p_dsi_bl; do
  DRV_WORK="$WORK_DIR/oot-$drv"
  rm -rf "$DRV_WORK"
  cp -r "$REPO_DIR/kernel/drivers/$drv" "$DRV_WORK"
  if [ "$USE_LLVM" -eq 1 ]; then
    make -C "$KBUILD" M="$DRV_WORK" ARCH=arm64 LLVM=1 "-j${JOBS}" modules
    make -C "$KBUILD" M="$DRV_WORK" ARCH=arm64 LLVM=1 INSTALL_MOD_PATH="$OUT_DIR/modules" modules_install
  else
    make -C "$KBUILD" M="$DRV_WORK" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- "-j${JOBS}" modules
    make -C "$KBUILD" M="$DRV_WORK" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- INSTALL_MOD_PATH="$OUT_DIR/modules" modules_install
  fi
done

echo "Kernel build complete:"
echo "  Image:          $OUT_DIR/Image"
echo "  DTB (ICNL9951R): $OUT_DIR/sm6375-samsung-gta9pwifi.dtb ($(stat -c '%s' "$OUT_DIR/sm6375-samsung-gta9pwifi.dtb") bytes)"
echo "  DTB (FT8203):    $OUT_DIR/sm6375-samsung-gta9pwifi-ft8203.dtb ($(stat -c '%s' "$OUT_DIR/sm6375-samsung-gta9pwifi-ft8203.dtb") bytes)"
echo "  DTB (HX83102J):  $OUT_DIR/sm6375-samsung-gta9pwifi-hx83102j.dtb ($(stat -c '%s' "$OUT_DIR/sm6375-samsung-gta9pwifi-hx83102j.dtb") bytes)"
echo "  Modules:        $OUT_DIR/modules/lib/modules/"
