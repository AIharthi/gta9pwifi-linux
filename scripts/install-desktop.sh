#!/usr/bin/env bash
set -euo pipefail

# Install hardware enablement (Qualcomm userspace, quad-speaker PipeWire/UCM2,
# udev backlight & touch rules, USB-C gadget, display/touch module loading,
# gta9p-diag diagnostic tool) and an optional desktop environment:
#   gnome | plasma | phosh | xfce | mango | none
#
# Run on the tablet (or inside a chroot) as root.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

DISTRO="debian"
TARGET_USER="aurora"
DE="mango"
PANEL="auto"
AUTOLOGIN=""
WITH_AURATUBE=""

usage() {
  cat << 'EOF'
Usage: install-desktop.sh [options]

Options:
  --distro <name>       debian | ubuntu | arch | fedora | alpine (default: debian)
  --user <username>     Target non-root user for desktop configs/autologin (default: aurora)
  --de <desktop>        Desktop environment to install:
                          gnome   - GNOME desktop + GDM
                          plasma  - KDE Plasma + SDDM + Maliit keyboard
                          phosh   - Phosh mobile/tablet shell + Phoc + Squeekboard
                          xfce    - XFCE4 + LightDM + Onboard
                          mango   - Custom patched MangoWC 0.19.15 + Waybar + Fuzzel + wvkbd (default)
                          none    - Hardware base & gta9p-diag only (bring your own DE/WM)
  --panel <type>        Display/touch module set: auto | icnl9951r | ft8203 | hx83102j (default: auto)
  --autologin           Enable display manager autologin for --user (default: on for mango, off otherwise)
  --no-autologin        Disable display manager autologin
  --with-auratube       Build and install AuraTube (Rust + GTK4 + libmpv)
  --no-auratube         Skip AuraTube build
  -h, --help            Show this help
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --distro)        DISTRO="$2"; shift 2 ;;
    --user)          TARGET_USER="$2"; shift 2 ;;
    --de)            DE="$2"; shift 2 ;;
    --panel)         PANEL="$2"; shift 2 ;;
    --autologin)     AUTOLOGIN=1; shift ;;
    --no-autologin)  AUTOLOGIN=0; shift ;;
    --with-auratube) WITH_AURATUBE=1; shift ;;
    --no-auratube)   WITH_AURATUBE=0; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

case "$DE" in
  gnome|plasma|phosh|xfce|mango|none) ;;
  *) echo "Unsupported --de: $DE (expected gnome|plasma|phosh|xfce|mango|none)" >&2; exit 1 ;;
esac

case "$DISTRO" in
  debian|ubuntu|arch|fedora|alpine) ;;
  *) echo "Unsupported --distro: $DISTRO (see docs/PORTING_TO_OTHER_DISTROS.md)" >&2; exit 1 ;;
esac

if [ "$PANEL" = "auto" ]; then
  if [ -r /proc/cmdline ] && grep -qi "hx83102" /proc/cmdline; then
    PANEL="hx83102j"
  elif [ -r /proc/cmdline ] && grep -qi "ft8203" /proc/cmdline; then
    PANEL="ft8203"
  else
    PANEL="icnl9951r"
  fi
fi
case "$PANEL" in
  icnl9951r|ft8203|hx83102j) ;;
  *) echo "Unsupported --panel: $PANEL (expected auto|icnl9951r|ft8203|hx83102j)" >&2; exit 1 ;;
esac

if [ -z "$AUTOLOGIN" ]; then
  [ "$DE" = "mango" ] && AUTOLOGIN=1 || AUTOLOGIN=0
fi

if [ -z "$WITH_AURATUBE" ]; then
  [ "$DE" = "mango" ] && WITH_AURATUBE=1 || WITH_AURATUBE=0
fi

if [ "$(id -u)" -ne 0 ]; then
  echo "Please run as root (or inside chroot)." >&2
  exit 1
fi

pkg_install() {
  case "$DISTRO" in
    debian|ubuntu)
      apt-get update
      apt-get install -y --no-install-recommends "$@" || true
      ;;
    arch)
      pacman -Syu --noconfirm --needed "$@" || true
      ;;
    fedora)
      dnf install -y "$@" || true
      ;;
    alpine)
      apk add --no-cache "$@" || true
      ;;
  esac
}

install_base_hardware() {
  echo "[1/3] Installing base hardware packages for $DISTRO (panel=$PANEL)..."
  case "$DISTRO" in
    debian|ubuntu)
      pkg_install \
        pipewire wireplumber pipewire-pulse alsa-utils \
        network-manager evtest libinput-tools usbutils \
        qrtr-tools protection-domain-mapper tqftpserv rmtfs \
        python3
      ;;
    arch)
      pkg_install \
        pipewire wireplumber pipewire-pulse alsa-utils \
        networkmanager evtest libinput usbutils python
      ;;
    fedora)
      pkg_install \
        pipewire wireplumber pipewire-pulseaudio alsa-utils \
        NetworkManager evtest libinput-utils usbutils python3
      ;;
    alpine)
      pkg_install \
        pipewire wireplumber pipewire-pulse alsa-utils \
        networkmanager evtest libinput-tools usbutils \
        qrtr pd-mapper tqftpserv rmtfs python3
      ;;
  esac

  echo "[2/3] Installing udev rules, modules-load config, audio UCM2, USB gadget, and gta9p-diag..."
  install -Dm755 "$REPO_DIR/desktop/bin/gta9p-brightness" /usr/local/bin/gta9p-brightness
  install -Dm755 "$REPO_DIR/scripts/gta9p-diag.sh" /usr/local/sbin/gta9p-diag
  install -Dm644 "$REPO_DIR/desktop/udev/90-gta9p-backlight.rules" /etc/udev/rules.d/90-gta9p-backlight.rules
  install -Dm644 "$REPO_DIR/desktop/udev/92-gta9p-touchscreen.rules" /etc/udev/rules.d/92-gta9p-touchscreen.rules
  install -Dm644 "$REPO_DIR/desktop/polkit/50-gta9p-poweroff.rules" /etc/polkit-1/rules.d/50-gta9p-poweroff.rules

  mkdir -p /etc/modules-load.d
  rm -f /etc/modules-load.d/gta9p-backlight.conf
  if [ "$PANEL" = "hx83102j" ]; then
    printf "dispcc-sm6375\npanel_hx83102j\nmsm\nhimax_hx83102j_spi\n" > /etc/modules-load.d/gta9p-display.conf
  elif [ "$PANEL" = "ft8203" ]; then
    printf "dispcc-sm6375\npanel_ft8203\nmsm\nfocaltech_ft8203_spi\n" > /etc/modules-load.d/gta9p-display.conf
  else
    printf "dispcc-sm6375\npanel_icnl9951r\nmsm\nchipone_tddi\n" > /etc/modules-load.d/gta9p-display.conf
  fi

  install -Dm644 "$REPO_DIR/desktop/wireplumber/51-gta9pwifi-audio.conf" /etc/wireplumber/wireplumber.conf.d/51-gta9pwifi-audio.conf
  install -Dm644 "$REPO_DIR/desktop/pipewire/51-gta9pwifi-upmix.conf" /etc/pipewire/pipewire-pulse.conf.d/51-gta9pwifi-upmix.conf
  install -Dm644 "$REPO_DIR/desktop/pipewire/51-gta9pwifi-upmix.conf" /etc/pipewire/client.conf.d/51-gta9pwifi-upmix.conf
  install -Dm644 "$REPO_DIR/desktop/ucm2/Samsung/gta9pwifi/gta9pwifi.conf" /usr/share/alsa/ucm2/Samsung/gta9pwifi/gta9pwifi.conf
  install -Dm644 "$REPO_DIR/desktop/ucm2/Samsung/gta9pwifi/HiFi.conf" /usr/share/alsa/ucm2/Samsung/gta9pwifi/HiFi.conf
  install -Dm644 "$REPO_DIR/desktop/ucm2/conf.d/sm6375/Samsung Galaxy Tab A9+.conf" "/usr/share/alsa/ucm2/conf.d/sm6375/Samsung Galaxy Tab A9+.conf"

  install -Dm755 "$REPO_DIR/boot/setup-usb-gadget.sh" /usr/local/sbin/setup-usb-gadget.sh
  install -Dm644 "$REPO_DIR/boot/usb-gadget.service" /etc/systemd/system/usb-gadget.service
  systemctl enable usb-gadget.service NetworkManager 2>/dev/null || true

  if command -v amixer >/dev/null 2>&1; then
    amixer -c 0 sset 'SEC_TDM_RX_0 Audio Mixer MultiMedia1' on 2>/dev/null || true
    alsactl store 2>/dev/null || true
  fi
}

configure_sddm_autologin() {
  local session="$1"
  mkdir -p /etc/sddm.conf.d
  cat > /etc/sddm.conf.d/autologin.conf << EOF
[Autologin]
User=${TARGET_USER}
Session=${session}
Relogin=false

[General]
DisplayServer=x11

[X11]
MinimumVT=1
EOF
}

install_auratube_if_requested() {
  if [ "$WITH_AURATUBE" -eq 1 ] && command -v cargo >/dev/null 2>&1 && [ -d "$REPO_DIR/apps/auratube" ]; then
    echo "Building AuraTube (Rust + GTK4 + libmpv)..."
    install -Dm755 "$REPO_DIR/desktop/bin/auratube-auth" /usr/local/bin/auratube-auth
    install -Dm644 "$REPO_DIR/desktop/auratube.svg" /usr/share/icons/hicolor/scalable/apps/auratube.svg
    install -Dm644 "$REPO_DIR/desktop/auratube.desktop" /usr/share/applications/auratube.desktop
    cargo build --release --manifest-path "$REPO_DIR/apps/auratube/Cargo.toml"
    install -Dm755 "$REPO_DIR/apps/auratube/target/release/auratube" /usr/local/bin/auratube
  fi
}

install_de_gnome() {
  echo "[3/3] Installing GNOME + GDM..."
  case "$DISTRO" in
    debian|ubuntu) pkg_install gnome-core gdm3 network-manager-gnome ;;
    arch)          pkg_install gnome gdm network-manager-applet ;;
    fedora)        pkg_install @gnome-desktop gdm nm-connection-editor ;;
    alpine)        pkg_install gnome gdm networkmanager-applet ;;
  esac
  if [ "$AUTOLOGIN" -eq 1 ]; then
    local gdm_conf="/etc/gdm3/custom.conf"
    [ -f /etc/gdm/custom.conf ] && gdm_conf="/etc/gdm/custom.conf"
    mkdir -p "$(dirname "$gdm_conf")"
    cat > "$gdm_conf" << EOF
[daemon]
AutomaticLoginEnable=true
AutomaticLogin=${TARGET_USER}
EOF
  fi
  systemctl enable gdm3 2>/dev/null || systemctl enable gdm 2>/dev/null || true
}

install_de_plasma() {
  echo "[3/3] Installing KDE Plasma + SDDM + Maliit keyboard..."
  case "$DISTRO" in
    debian|ubuntu) pkg_install kde-plasma-desktop sddm maliit-keyboard ;;
    arch)          pkg_install plasma-desktop sddm maliit-keyboard ;;
    fedora)        pkg_install @kde-desktop sddm ;;
    alpine)        pkg_install plasma-desktop sddm ;;
  esac
  [ "$AUTOLOGIN" -eq 1 ] && configure_sddm_autologin "plasma.desktop"
  systemctl enable sddm 2>/dev/null || true
}

install_de_phosh() {
  echo "[3/3] Installing Phosh + Phoc + Squeekboard..."
  case "$DISTRO" in
    debian|ubuntu) pkg_install phosh phosh-core phoc squeekboard ;;
    arch)          pkg_install phosh phoc squeekboard ;;
    fedora)        pkg_install phosh phoc squeekboard ;;
    alpine)        pkg_install phosh phoc squeekboard ;;
  esac
  systemctl enable phosh 2>/dev/null || true
}

install_de_xfce() {
  echo "[3/3] Installing XFCE4 + LightDM + Onboard..."
  case "$DISTRO" in
    debian|ubuntu) pkg_install xfce4 xfce4-goodies lightdm onboard ;;
    arch)          pkg_install xfce4 lightdm lightdm-gtk-greeter onboard ;;
    fedora)        pkg_install @xfce-desktop lightdm onboard ;;
    alpine)        pkg_install xfce4 lightdm onboard ;;
  esac
  systemctl enable lightdm 2>/dev/null || true
}

install_de_mango() {
  echo "[3/3] Installing patched MangoWC 0.19.15 + Waybar + Fuzzel + wvkbd-mobintl..."
  case "$DISTRO" in
    debian|ubuntu)
      pkg_install \
        git meson ninja-build pkg-config gcc g++ wayland-protocols \
        libwlroots-0.18-dev libwayland-dev libinput-dev libxkbcommon-dev \
        libpixman-1-dev libdrm-dev libscenefx-dev libpcre2-dev \
        waybar fuzzel swaybg sddm fonts-font-awesome fonts-dejavu-core \
        network-manager-gnome grim
      ;;
    arch)
      pkg_install \
        git meson ninja pkgconf base-devel wayland-protocols wlroots \
        waybar fuzzel swaybg sddm ttf-font-awesome ttf-dejavu \
        network-manager-applet grim
      ;;
    fedora)
      pkg_install \
        git meson ninja-build pkgconf-pkg-config gcc gcc-c++ wayland-protocols-devel \
        wlroots-devel wayland-devel libinput-devel libxkbcommon-devel \
        waybar fuzzel swaybg sddm fontawesome-fonts dejavu-sans-fonts \
        nm-connection-editor grim
      ;;
    alpine)
      pkg_install \
        git meson ninja pkgconf build-base wayland-protocols wlroots-dev \
        waybar fuzzel swaybg font-awesome font-dejavu \
        nm-applet grim
      ;;
  esac

  local work
  work="$(mktemp -d)"
  trap 'rm -rf "$work"' EXIT
  git clone --depth 1 --branch 0.19.15 https://github.com/mangowm/mango.git "$work/mango"
  git -C "$work/mango" apply "$REPO_DIR/desktop/mango-patches/0001-mango-0.19.15-touch-and-osk-popup.patch"
  meson setup "$work/mango/build" "$work/mango" --prefix=/usr/local
  ninja -C "$work/mango/build"
  ninja -C "$work/mango/build" install

  install -Dm755 "$REPO_DIR/desktop/mango-session" /usr/local/bin/mango-session
  install -Dm755 "$REPO_DIR/desktop/bin/gta9p-close" /usr/local/bin/gta9p-close
  install -Dm644 "$REPO_DIR/desktop/mango.desktop" /usr/local/share/wayland-sessions/mango.desktop
  mkdir -p /usr/share/wayland-sessions
  cp /usr/local/share/wayland-sessions/mango.desktop /usr/share/wayland-sessions/mango.desktop

  local user_home
  user_home="$(eval echo "~$TARGET_USER")"
  mkdir -p "$user_home/.config/mango" "$user_home/.config/waybar" "$user_home/.config/fuzzel"
  cp "$REPO_DIR/desktop/mango/config.conf" "$user_home/.config/mango/config.conf"
  cp "$REPO_DIR/desktop/waybar/config.jsonc" "$user_home/.config/waybar/config.jsonc"
  cp "$REPO_DIR/desktop/waybar/style.css" "$user_home/.config/waybar/style.css"
  cp "$REPO_DIR/desktop/fuzzel/fuzzel.ini" "$user_home/.config/fuzzel/fuzzel.ini"
  chown -R "$TARGET_USER:$TARGET_USER" "$user_home/.config"

  [ "$AUTOLOGIN" -eq 1 ] && configure_sddm_autologin "mango.desktop"
  systemctl enable sddm 2>/dev/null || true
}

install_base_hardware

case "$DE" in
  gnome)  install_de_gnome ;;
  plasma) install_de_plasma ;;
  phosh)  install_de_phosh ;;
  xfce)   install_de_xfce ;;
  mango)  install_de_mango ;;
  none)
    echo "[3/3] Skipping desktop environment (--de none)."
    echo "      Hardware base, audio UCM2, udev rules, USB gadget, and /usr/local/sbin/gta9p-diag are installed."
    ;;
esac

install_auratube_if_requested

echo "Installation complete (distro=$DISTRO, panel=$PANEL, de=$DE, autologin=$AUTOLOGIN)."
