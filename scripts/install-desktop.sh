#!/usr/bin/env bash
set -euo pipefail

# Install touch-first MangoWC 0.19.15 desktop, Waybar, Fuzzel, wvkbd-mobintl,
# Qualcomm userspace services, ALSA mixer state, and SDDM autologin.
# Run on the tablet (or inside a chroot) as root.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

DISTRO="debian"
TARGET_USER="aurora"

usage() {
  cat << 'EOF'
Usage: install-desktop.sh [--distro debian|ubuntu|arch|fedora|alpine] [--user <username>]
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --distro) DISTRO="$2"; shift 2 ;;
    --user)   TARGET_USER="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

if [ "$(id -u)" -ne 0 ]; then
  echo "Please run as root (or inside chroot)." >&2
  exit 1
fi

echo "[1/5] Installing packages for $DISTRO..."
case "$DISTRO" in
  debian|ubuntu)
    apt-get update
    apt-get install -y --no-install-recommends \
      git meson ninja-build pkg-config gcc g++ wayland-protocols \
      libwlroots-0.18-dev libwayland-dev libinput-dev libxkbcommon-dev \
      libpixman-1-dev libdrm-dev libscenefx-dev libpcre2-dev \
      waybar fuzzel swaybg sddm fonts-font-awesome fonts-dejavu-core \
      pipewire wireplumber pipewire-pulse alsa-utils \
      network-manager network-manager-gnome grim \
      qrtr-tools protection-domain-mapper tqftpserv rmtfs || true
    ;;
  arch)
    pacman -Syu --noconfirm --needed \
      git meson ninja pkgconf base-devel wayland-protocols wlroots \
      waybar fuzzel swaybg sddm ttf-font-awesome ttf-dejavu \
      pipewire wireplumber pipewire-pulse alsa-utils \
      networkmanager network-manager-applet grim || true
    ;;
  fedora)
    dnf install -y \
      git meson ninja-build pkgconf-pkg-config gcc gcc-c++ wayland-protocols-devel \
      wlroots-devel wayland-devel libinput-devel libxkbcommon-devel \
      waybar fuzzel swaybg sddm fontawesome-fonts dejavu-sans-fonts \
      pipewire wireplumber pipewire-pulseaudio alsa-utils \
      NetworkManager nm-connection-editor grim || true
    ;;
  alpine)
    apk add --no-cache \
      git meson ninja pkgconf build-base wayland-protocols wlroots-dev \
      waybar fuzzel swaybg font-awesome font-dejavu \
      pipewire wireplumber pipewire-pulse alsa-utils \
      networkmanager nm-applet grim qrtr pd-mapper tqftpserv rmtfs || true
    ;;
  *)
    echo "Unsupported --distro: $DISTRO (see docs/PORTING_TO_OTHER_DISTROS.md)" >&2
    exit 1
    ;;
esac

echo "[2/5] Building patched MangoWC 0.19.15..."
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
git clone --depth 1 --branch 0.19.15 https://github.com/mangowm/mango.git "$WORK/mango"
git -C "$WORK/mango" apply "$REPO_DIR/desktop/mango-patches/0001-mango-0.19.15-touch-and-osk-popup.patch"
meson setup "$WORK/mango/build" "$WORK/mango" --prefix=/usr/local
ninja -C "$WORK/mango/build"
ninja -C "$WORK/mango/build" install

echo "[3/5] Installing session wrapper, desktop configs, and systemd helpers..."
install -Dm755 "$REPO_DIR/desktop/mango-session" /usr/local/bin/mango-session
install -Dm755 "$REPO_DIR/desktop/bin/gta9p-close" /usr/local/bin/gta9p-close
install -Dm755 "$REPO_DIR/desktop/bin/gta9p-brightness" /usr/local/bin/gta9p-brightness
install -Dm755 "$REPO_DIR/desktop/bin/auratube-auth" /usr/local/bin/auratube-auth
install -Dm644 "$REPO_DIR/desktop/auratube.svg" /usr/share/icons/hicolor/scalable/apps/auratube.svg
install -Dm644 "$REPO_DIR/desktop/auratube.desktop" /usr/share/applications/auratube.desktop
install -Dm644 "$REPO_DIR/desktop/udev/90-gta9p-backlight.rules" /etc/udev/rules.d/90-gta9p-backlight.rules
install -Dm644 "$REPO_DIR/desktop/udev/92-gta9p-touchscreen.rules" /etc/udev/rules.d/92-gta9p-touchscreen.rules
install -Dm644 "$REPO_DIR/desktop/polkit/50-gta9p-poweroff.rules" /etc/polkit-1/rules.d/50-gta9p-poweroff.rules
mkdir -p /etc/modules-load.d
rm -f /etc/modules-load.d/gta9p-backlight.conf
printf "dispcc-sm6375\npanel_icnl9951r\nmsm\n" > /etc/modules-load.d/gta9p-display.conf
install -Dm644 "$REPO_DIR/desktop/mango.desktop" /usr/local/share/wayland-sessions/mango.desktop

if command -v cargo >/dev/null 2>&1 && [ -d "$REPO_DIR/apps/auratube" ]; then
  echo "Building AuraTube (Rust + GTK4 + libmpv)..."
  cargo build --release --manifest-path "$REPO_DIR/apps/auratube/Cargo.toml"
  install -Dm755 "$REPO_DIR/apps/auratube/target/release/auratube" /usr/local/bin/auratube
fi
mkdir -p /usr/share/wayland-sessions
cp /usr/local/share/wayland-sessions/mango.desktop /usr/share/wayland-sessions/mango.desktop

USER_HOME="$(eval echo "~$TARGET_USER")"
mkdir -p "$USER_HOME/.config/mango" "$USER_HOME/.config/waybar" "$USER_HOME/.config/fuzzel"
cp "$REPO_DIR/desktop/mango/config.conf" "$USER_HOME/.config/mango/config.conf"
cp "$REPO_DIR/desktop/waybar/config.jsonc" "$USER_HOME/.config/waybar/config.jsonc"
cp "$REPO_DIR/desktop/waybar/style.css" "$USER_HOME/.config/waybar/style.css"
cp "$REPO_DIR/desktop/fuzzel/fuzzel.ini" "$USER_HOME/.config/fuzzel/fuzzel.ini"
chown -R "$TARGET_USER:$TARGET_USER" "$USER_HOME/.config"

echo "[4/5] Configuring SDDM autologin for $TARGET_USER..."
mkdir -p /etc/sddm.conf.d
sed "s/__USER__/${TARGET_USER}/g" "$REPO_DIR/desktop/sddm-autologin.conf.template" > /etc/sddm.conf.d/autologin.conf

echo "[5/5] Enabling USB gadget + WirePlumber/UCM2 + ALSA SEC_TDM speaker mixer..."
install -Dm644 "$REPO_DIR/desktop/wireplumber/51-gta9pwifi-audio.conf" /etc/wireplumber/wireplumber.conf.d/51-gta9pwifi-audio.conf
install -Dm644 "$REPO_DIR/desktop/pipewire/51-gta9pwifi-upmix.conf" /etc/pipewire/pipewire-pulse.conf.d/51-gta9pwifi-upmix.conf
install -Dm644 "$REPO_DIR/desktop/pipewire/51-gta9pwifi-upmix.conf" /etc/pipewire/client.conf.d/51-gta9pwifi-upmix.conf
install -Dm644 "$REPO_DIR/desktop/ucm2/Samsung/gta9pwifi/gta9pwifi.conf" /usr/share/alsa/ucm2/Samsung/gta9pwifi/gta9pwifi.conf
install -Dm644 "$REPO_DIR/desktop/ucm2/Samsung/gta9pwifi/HiFi.conf" /usr/share/alsa/ucm2/Samsung/gta9pwifi/HiFi.conf
install -Dm644 "$REPO_DIR/desktop/ucm2/conf.d/sm6375/Samsung Galaxy Tab A9+.conf" "/usr/share/alsa/ucm2/conf.d/sm6375/Samsung Galaxy Tab A9+.conf"

install -Dm755 "$REPO_DIR/boot/setup-usb-gadget.sh" /usr/local/sbin/setup-usb-gadget.sh
install -Dm644 "$REPO_DIR/boot/usb-gadget.service" /etc/systemd/system/usb-gadget.service
systemctl enable usb-gadget.service NetworkManager sddm 2>/dev/null || true

if command -v amixer >/dev/null 2>&1; then
  amixer -c 0 sset 'SEC_TDM_RX_0 Audio Mixer MultiMedia1' on 2>/dev/null || true
  alsactl store 2>/dev/null || true
fi

echo "Desktop installation complete."
