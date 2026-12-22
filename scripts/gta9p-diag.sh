#!/usr/bin/env bash
set -euo pipefail

# gta9p-diag: One-command sanitized hardware & bring-up diagnostic tool
# for Samsung Galaxy Tab A9+ Wi-Fi (SM-X210 / SM-X210R / gta9pwifi).
#
# STRICT SAFETY GUARDRAILS:
#   - NEVER reads /sys/kernel/debug/regmap/5990000.clock-controller/registers
#   - NEVER reads /sys/bus/spi/devices/spi0.0/misc/diffdata or writes debug_spi
#   - NEVER reads write-only DSI0 offsets 0x114 or 0x118 (triggers SIGBUS)
#   - Automatically redacts serial numbers, MAC addresses, and PSKs/passwords

MODE="collect"
OUT_PATH=""
NO_MMIO=0
COMPARE_A=""
COMPARE_B=""
STOCK_IMG=""

usage() {
  cat << 'EOF'
Usage:
  gta9p-diag [--output <path>] [--no-mmio]
      Collect a full sanitized diagnostic report on the tablet (default: /tmp/gta9p-diag-YYYYMMDD-HHMMSS.txt).

  gta9p-diag --compare <report_a> <report_b>
      Diff [MMIO_REGS] sections (e.g. bootloader simpledrm vs native msm_dpu) with decoded hints.

  gta9p-diag --dump-stock-dt <image> [--output <path>]
      Extract board/panel/touch DT sections from a stock vendor_boot.img, dtbo.img, or twrp.img.

  -h, --help
      Show this help.
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --output|-o)     OUT_PATH="$2"; shift 2 ;;
    --no-mmio)       NO_MMIO=1; shift ;;
    --compare)       MODE="compare"; COMPARE_A="$2"; COMPARE_B="$3"; shift 3 ;;
    --dump-stock-dt) MODE="dump_dt"; STOCK_IMG="$2"; shift 2 ;;
    -h|--help)       usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

# ---------------------------------------------------------------------------
# Mode: --compare <fileA> <fileB>
# ---------------------------------------------------------------------------
if [ "$MODE" = "compare" ]; then
  if [ ! -f "$COMPARE_A" ] || [ ! -f "$COMPARE_B" ]; then
    echo "ERROR: Both files must exist: $COMPARE_A , $COMPARE_B" >&2
    exit 1
  fi
  python3 - "$COMPARE_A" "$COMPARE_B" << 'PY'
import re, sys

def parse_mmio(path):
    in_sec = False
    regs = {}
    with open(path, "r", errors="replace") as f:
        for line in f:
            s = line.strip()
            if s == "[MMIO_REGS]":
                in_sec = True
                continue
            if in_sec and s.startswith("[") and s.endswith("]"):
                break
            if in_sec:
                m = re.match(r"^(0x[0-9a-fA-F]+)\s+(\S+)\s+=\s+(0x[0-9a-fA-F]+)", s)
                if m:
                    regs[(m.group(2), m.group(1).lower())] = int(m.group(3), 16)
    return regs

HINTS = {
    ("DSI0", "0x05e94004"): lambda v: f"CTRL: en={v&1} vid={(v>>1)&1} cmd={(v>>2)&1}",
    ("DSI0", "0x05e94008"): lambda v: f"STATUS0: cmd_stuck_bits=0x{v&3:x}",
    ("DSI0", "0x05e9400c"): lambda v: f"FIFO_STATUS: err_bits=0x{v&0x44440009:08x}",
    ("DSI0", "0x05e942a0"): lambda v: (
        f"VID_COMP_CTRL: {'1 pkt/line (expected 0x04b00b01)' if (v>>16)==0x04b0 else f'word_cnt={v>>16}'}"
    ),
    ("DPU_DSC_0", "0x05e81004"): lambda v: (
        f"DSC0 ENC_0_0: block_pred={(v>>7)&1} convert_rgb={(v>>4)&1} (SM6375 stock=0x0028804a)"
    ),
}

a = parse_mmio(sys.argv[1])
b = parse_mmio(sys.argv[2])
keys = sorted(set(a) | set(b), key=lambda k: (k[0], int(k[1], 16)))

diffs = 0
print(f"Comparing MMIO registers:\n  A: {sys.argv[1]}\n  B: {sys.argv[2]}\n")
for k in keys:
    va = a.get(k)
    vb = b.get(k)
    if va == vb:
        continue
    diffs += 1
    sa = f"0x{va:08x}" if va is not None else "  (missing)"
    sb = f"0x{vb:08x}" if vb is not None else "  (missing)"
    print(f"  {k[0]:10s} {k[1]}:  A={sa}  B={sb}")
    if k in HINTS:
        if va is not None:
            print(f"      A hint: {HINTS[k](va)}")
        if vb is not None:
            print(f"      B hint: {HINTS[k](vb)}")

if diffs == 0:
    print("No MMIO register differences found.")
else:
    print(f"\nTotal differing registers: {diffs}")
PY
  exit 0
fi

# ---------------------------------------------------------------------------
# Mode: --dump-stock-dt <image>
# ---------------------------------------------------------------------------
if [ "$MODE" = "dump_dt" ]; then
  if [ ! -f "$STOCK_IMG" ]; then
    echo "ERROR: Image not found: $STOCK_IMG" >&2
    exit 1
  fi
  if ! command -v dtc >/dev/null 2>&1; then
    echo "ERROR: dtc is required for --dump-stock-dt (install device-tree-compiler)" >&2
    exit 1
  fi
  [ -z "$OUT_PATH" ] && OUT_PATH="/tmp/gta9p-stock-dt-$(date +%Y%m%d-%H%M%S).txt"
  python3 - "$STOCK_IMG" "$OUT_PATH" << 'PY'
import re, struct, subprocess, sys

img_path, out_path = sys.argv[1], sys.argv[2]
data = open(img_path, "rb").read()
magic = b"\xd0\x0d\xfe\xed"

INTERESTING = re.compile(
    r"(qcom,board-id|qcom,msm-id|mdss_dsi_|Panel_ft8203|Panel_icnl9951|Panel_hx83102j|"
    r"focaltech|chipone|himax|jadard|qupv3_se0_spi|qcom,mdss-dsi-panel-name|"
    r"qcom,mdss-dsi-panel-width|qcom,mdss-dsi-panel-height|qcom,mdss-dsi-h-|"
    r"qcom,mdss-dsi-v-|qcom,mdss-dsi-panel-framerate|qcom,mdss-dsi-reset-sequence|"
    r"qcom,mdss-dsi-bl-max-level|qcom,mdss-dsi-panel-orientation|spi-max-frequency|"
    r"reset-gpio|irq-gpio|interrupts\s*=)",
    re.I,
)

pos = 0
found = 0
sections = [f"# gta9p-diag --dump-stock-dt\n# source: {img_path}\n# size: {len(data)} bytes\n"]

while True:
    idx = data.find(magic, pos)
    if idx == -1:
        break
    if idx + 40 <= len(data):
        totalsize = struct.unpack(">I", data[idx+4:idx+8])[0]
        off_struct = struct.unpack(">I", data[idx+8:idx+12])[0]
        if 128 <= totalsize <= 16 * 1024 * 1024 and off_struct < totalsize and idx + totalsize <= len(data):
            blob = data[idx:idx+totalsize]
            proc = subprocess.run(
                ["dtc", "-I", "dtb", "-O", "dts"],
                input=blob,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )
            if proc.returncode == 0 and proc.stdout:
                dts = proc.stdout.decode("utf-8", errors="replace")
                found += 1
                sections.append(f"\n=== FDT #{found} offset=0x{idx:x} size={totalsize} ===")
                lines = dts.splitlines()
                keep = set()
                in_touch_node = False
                brace_depth = 0
                for i, line in enumerate(lines):
                    if re.search(r"(focaltech@|chipone_tddi@|himax@|himax_ts@|jadard@|Panel_ft8203|Panel_hx83102j)", line, re.I):
                        for j in range(i, min(len(lines), i + 28)):
                            keep.add(j)
                    if INTERESTING.search(line):
                        keep.add(i)
                for i in sorted(keep):
                    txt = lines[i]
                    if len(txt) > 220:
                        txt = txt[:220] + " ...[truncated]"
                    sections.append(f"L{i+1}: {txt}")
                pos = idx + totalsize
                continue
    pos = idx + 4

sections.append(f"\n# total valid FDT blobs decompiled: {found}\n")
with open(out_path, "w") as f:
    f.write("\n".join(sections))
print(f"Decompiled {found} FDT blob(s) -> {out_path}")
PY
  exit 0
fi

# ---------------------------------------------------------------------------
# Mode: default report collection
# ---------------------------------------------------------------------------
[ -z "$OUT_PATH" ] && OUT_PATH="/tmp/gta9p-diag-$(date +%Y%m%d-%H%M%S).txt"

redact_stream() {
  sed -E \
    -e 's/(androidboot\.serialno=)[^[:space:]]+/\1[REDACTED]/g' \
    -e 's/(serialno=)[^[:space:]]+/\1[REDACTED]/g' \
    -e 's/(wifi_mac=)[^[:space:]]+/\1[REDACTED]/g' \
    -e 's/(bt_mac=)[^[:space:]]+/\1[REDACTED]/g' \
    -e 's/([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}/[MAC-REDACTED]/g' \
    -e 's/((psk|password|passwd|passphrase)[[:space:]]*=[[:space:]]*).*/\1[REDACTED]/Ig'
}

section() {
  printf '\n[%s]\n' "$1"
}

CMDLINE=""
[ -r /proc/cmdline ] && CMDLINE="$(cat /proc/cmdline)"
DETECTED_PANEL="$(echo "$CMDLINE" | grep -oE 'msm_drm\.dsi_display0=[^[:space:]]+' || true)"
[ -z "$DETECTED_PANEL" ] && DETECTED_PANEL="(not present in cmdline)"

{
  echo "# gta9p-diag report"
  echo "# date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "# host: $(hostname 2>/dev/null || echo unknown)"
  echo "# note: serial numbers, MAC addresses, and secrets are automatically redacted."

  section "SYSTEM"
  uname -a 2>/dev/null || true
  [ -r /etc/os-release ] && grep -E '^(PRETTY_NAME|ID|VERSION_ID)=' /etc/os-release || true
  [ -r /proc/device-tree/model ] && { printf 'dt_model='; tr -d '\0' < /proc/device-tree/model; echo; } || true
  [ -r /proc/device-tree/compatible ] && { printf 'dt_compatible='; tr '\0' ' ' < /proc/device-tree/compatible; echo; } || true
  echo "detected_panel=$DETECTED_PANEL"
  echo "cmdline=$CMDLINE"

  section "MODULES"
  lsmod 2>/dev/null | grep -E '^(Module|msm|dispcc|gpucc|panel_|chipone|focaltech|himax|fs1958|cw2217|ath10k|gta9p)' || true
  for m in panel_icnl9951r panel_ft8203 panel_hx83102j focaltech_ft8203_spi himax_hx83102j_spi chipone_tddi; do
    if command -v modinfo >/dev/null 2>&1; then
      echo "--- modinfo $m ---"
      modinfo -F filename -F version -F parm "$m" 2>/dev/null || echo "(not installed)"
    fi
  done

  section "DRM_AND_BACKLIGHT"
  for card in /sys/class/drm/card[0-9]; do
    [ -e "$card" ] || continue
    drv="$(basename "$(readlink -f "$card/device/driver" 2>/dev/null)" 2>/dev/null || echo none)"
    echo "card=$(basename "$card") driver=$drv"
  done
  for conn in /sys/class/drm/card*-*; do
    [ -e "$conn/status" ] || continue
    printf '%s: status=%s modes=%s\n' \
      "$(basename "$conn")" \
      "$(cat "$conn/status" 2>/dev/null || echo ?)" \
      "$(tr '\n' ',' < "$conn/modes" 2>/dev/null | sed 's/,$//')"
  done
  for bl in /sys/class/backlight/*; do
    [ -d "$bl" ] || continue
    printf 'backlight=%s brightness=%s max_brightness=%s actual=%s\n' \
      "$(basename "$bl")" \
      "$(cat "$bl/brightness" 2>/dev/null || echo ?)" \
      "$(cat "$bl/max_brightness" 2>/dev/null || echo ?)" \
      "$(cat "$bl/actual_brightness" 2>/dev/null || echo ?)"
  done

  section "MMIO_REGS"
  if [ "$NO_MMIO" -eq 1 ]; then
    echo "# skipped (--no-mmio)"
  elif [ "$(id -u)" -ne 0 ]; then
    echo "# skipped (not running as root)"
  elif [ ! -r /dev/mem ]; then
    echo "# skipped (/dev/mem not readable)"
  elif [ ! -e /sys/class/drm/card0 ] && [ ! -e /sys/class/drm/card1 ]; then
    echo "# skipped (no DRM card present; MDSS may be unclocked)"
  elif ! command -v python3 >/dev/null 2>&1; then
    echo "# skipped (python3 not found)"
  else
    python3 - << 'PY'
import mmap, os, struct

PAGE = 4096
# Explicit safe read-only allowlist.
# NEVER read DSI0 0x114 or 0x118 (write-only RESET -> SIGBUS).
BLOCKS = [
    ("DSI0", 0x05e94000, [
        0x000, 0x004, 0x008, 0x00c, 0x010, 0x014, 0x024, 0x028,
        0x02c, 0x030, 0x034, 0x038, 0x03c, 0x080, 0x0ac, 0x10c,
        0x110, 0x11c, 0x120, 0x1e4, 0x2a0, 0x2a4,
    ]),
    ("DSI0_PHY", 0x05e94400, [
        0x000, 0x004, 0x008, 0x00c, 0x010, 0x014, 0x018, 0x01c,
        0x020, 0x038, 0x040, 0x044,
    ]),
    ("DPU_DSC_0", 0x05e81000, list(range(0x000, 0x080, 4))),
    ("DPU_INTF_1", 0x05e6b800, list(range(0x000, 0x0fc, 4))),
]

try:
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
except OSError as e:
    print(f"# open /dev/mem failed: {e}")
    raise SystemExit(0)

try:
    for name, base, offsets in BLOCKS:
        page_base = base & ~(PAGE - 1)
        page_off = base - page_base
        try:
            mm = mmap.mmap(fd, PAGE, mmap.MAP_SHARED, mmap.PROT_READ, offset=page_base)
        except OSError as e:
            print(f"# {name} mmap failed: {e}")
            continue
        try:
            for off in offsets:
                if name == "DSI0" and off in (0x114, 0x118):
                    continue
                val = struct.unpack_from("<I", mm, page_off + off)[0]
                print(f"0x{base + off:08x} {name:10s} = 0x{val:08x}")
        finally:
            mm.close()
finally:
    os.close(fd)
PY
  fi

  section "CLOCKS_FILTERED"
  if [ -r /sys/kernel/debug/clk/clk_summary ]; then
    grep -E '(clock|disp_cc|dsi0|mdp|vsync|esc0|byte0|pclk0)' /sys/kernel/debug/clk/clk_summary 2>/dev/null | head -n 60 || true
  else
    echo "(debugfs clk_summary not mounted/readable)"
  fi

  section "INTERRUPTS_FILTERED"
  grep -E '(CPU|mdss|dsi|spi|fts|focaltech|himax|hx83102|chipone|gpio|ufshc|gpu)' /proc/interrupts 2>/dev/null || true

  section "SPI_AND_TOUCH"
  for dev in /sys/bus/spi/devices/*; do
    [ -e "$dev" ] || continue
    name="$(basename "$dev")"
    modalias="$(cat "$dev/modalias" 2>/dev/null || echo ?)"
    drv="$(basename "$(readlink -f "$dev/driver" 2>/dev/null)" 2>/dev/null || echo none)"
    echo "spi=$name driver=$drv modalias=$modalias"
    # Safe focaltech_ft8203_spi / himax_hx83102j_spi sysfs nodes ONLY (never touch chipone misc/diffdata or debug_spi)
    for attr in status last_packet reg_dump; do
      if [ -r "$dev/$attr" ]; then
        echo "--- $name/$attr ---"
        cat "$dev/$attr" 2>/dev/null || true
      fi
    done
  done
  echo "--- /proc/bus/input/devices ---"
  cat /proc/bus/input/devices 2>/dev/null || true

  section "GPIOS_FILTERED"
  if [ -r /sys/kernel/debug/gpio ]; then
    grep -E '(gpiochip|gpio-21|gpio-22|gpio-43|gpio-69|gpio-94|pmr735a|reset|irq|fts|focaltech|himax|chipone|fs1958)' /sys/kernel/debug/gpio 2>/dev/null || true
  else
    echo "(debugfs gpio not mounted/readable)"
  fi

  section "FIRMWARE_FILES"
  for d in /lib/firmware/qcom/sm6375/samsung/gta9pwifi /lib/firmware/ath10k/WCN3990/hw1.0; do
    echo "--- $d ---"
    if [ -d "$d" ]; then
      ls -lh "$d" 2>/dev/null || true
    else
      echo "(missing)"
    fi
  done

  section "AUDIO_BATTERY_NETWORK"
  aplay -l 2>/dev/null || echo "(aplay not available or no cards)"
  for ps in /sys/class/power_supply/*; do
    [ -d "$ps" ] || continue
    echo "power_supply=$(basename "$ps") status=$(cat "$ps/status" 2>/dev/null || echo ?) capacity=$(cat "$ps/capacity" 2>/dev/null || echo ?) voltage_now=$(cat "$ps/voltage_now" 2>/dev/null || echo ?)"
  done
  ip -br link 2>/dev/null || true
  for svc in usb-gadget.service NetworkManager qrtr-ns pd-mapper protection-domain-mapper tqftpserv rmtfs sddm gdm gdm3 lightdm phosh; do
    st="$(systemctl is-active "$svc" 2>/dev/null || echo unknown)"
    [ "$st" != "unknown" ] && echo "service $svc: $st"
  done

  section "DMESG_FILTERED"
  dmesg 2>/dev/null | grep -iE '(msm|dpu|dsi|dsc|dispcc|panel|icnl|ft8203|focaltech|hx83102|himax|chipone|spi|touch|backlight|fs1958|cw2217|ath10k|remoteproc|qcom|error|fail|timeout)' | tail -n 200 || true
} 2>&1 | redact_stream > "$OUT_PATH"

echo "Diagnostic report written to: $OUT_PATH"
echo "--- Summary ---"
echo "  Panel (cmdline): $DETECTED_PANEL"
grep -E '^card=' "$OUT_PATH" | sed 's/^/  DRM: /' || echo "  DRM: (none)"
grep -E '^backlight=' "$OUT_PATH" | sed 's/^/  /' || echo "  backlight: (none)"
grep -E '^spi=' "$OUT_PATH" | sed 's/^/  /' || echo "  spi: (none)"
echo "Attach $OUT_PATH to your GitHub issue (serials/MACs/PSKs are redacted)."
