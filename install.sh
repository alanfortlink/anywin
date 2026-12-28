#!/bin/sh
# Installs or updates AnyWin on this Mac or Linux computer, for this user:
#
#   curl -fsSL https://raw.githubusercontent.com/alanfortlink/anywin/main/install.sh | sh
#
# Options go after `sh -s --`:
#   --client      Linux: only open other computers' apps here, don't share this one's
#   --uninstall   remove it again; settings stay
#   -y            install missing packages without asking
#
# On a Mac it puts AnyWin.app in ~/Applications. On Linux it builds AnyWin here, for the libraries you have, into ~/.local.
# Only missing system packages need sudo, and it asks first. ANYWIN_BASE_URL is another place to download from.
set -eu
BASE=${ANYWIN_BASE_URL:-https://github.com/alanfortlink/anywin/releases/latest/download}
share=1 yes= remove=
for a in "$@"; do case "$a" in
  --client) share= ;; --uninstall) remove=1 ;; -y) yes=1 ;;
  *) echo "AnyWin: unknown option $a (there are --client, --uninstall and -y)" >&2; exit 2 ;;
esac; done
say() { printf '%s\n' "$*"; }
fail() { printf 'AnyWin: %s\n' "$*" >&2; exit 1; }
ask() {     # yes unless told no; no if there is nobody to ask
  [ -n "$yes" ] && return 0
  { printf '%s [Y/n] ' "$1" > /dev/tty && read -r answer < /dev/tty; } 2>/dev/null || return 1
  case "$answer" in [nN]*) return 1 ;; esac
}
get() { curl -fsSL -o "$2" "$BASE/$1" || fail "can't download $BASE/$1"; }
system=$(uname -s)
bin=$HOME/.local/bin

if [ -n "$remove" ]; then
  if [ "$system" = Darwin ]; then
    pkill -x anywin || true
    rm -rf "$HOME/Applications/AnyWin.app"
  else
    systemctl --user disable --now anywin 2>/dev/null || true
    rm -rf "$HOME/.local/lib/anywin" "$HOME/.config/systemd/user/anywin.service"
    rm -f "$bin/anywin" "$bin/anywin-server" "$bin/anywin-screen" "$bin/anywin-apps" "$bin/anywin-pair" \
      "$HOME/.local/share/applications/anywin.desktop" "$HOME/.local/share/icons/hicolor/512x512/apps/anywin.png"
    systemctl --user daemon-reload 2>/dev/null || true
  fi
  say "AnyWin is removed. Its settings and key are still in ~/.config/anywin, ~/.local/state/anywin and, on a Mac, ~/Library/Application Support/AnyWin."
  exit 0
fi

command -v curl >/dev/null || fail "needs curl"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# ---------- Mac ----------

if [ "$system" = Darwin ]; then
  v=$(sw_vers -productVersion)
  major=${v%%.*} rest=${v#*.}; minor=${rest%%.*}
  [ "$major" -gt 14 ] || { [ "$major" -eq 14 ] && [ "$minor" -ge 2 ]; } || fail "needs macOS 14.2 or newer; this is $v"
  get AnyWin-mac.zip "$tmp/a.zip"
  ditto -x -k "$tmp/a.zip" "$tmp/a"
  codesign --verify --strict "$tmp/a/AnyWin.app" || fail "the download is damaged"
  mkdir -p "$HOME/Applications"
  pkill -x anywin && sleep 1 || true        # windows from other computers come back when it opens again
  rm -rf "$HOME/Applications/AnyWin.app"
  mv "$tmp/a/AnyWin.app" "$HOME/Applications/"
  [ -n "${ANYWIN_NO_OPEN:-}" ] || open "$HOME/Applications/AnyWin.app"
  say "AnyWin is installed in ~/Applications, and open."
  [ -d /Applications/Tailscale.app ] || command -v tailscale >/dev/null || say "It needs Tailscale too: https://tailscale.com/download"
  say "Next: add another computer, connect a phone, or share this Mac's windows. All three are in AnyWin's list."
  exit 0
fi

# ---------- Linux ----------

[ "$system" = Linux ] || fail "is for Mac, Linux and Android"
[ "$(id -u)" != 0 ] || [ -n "${ANYWIN_ROOT:-}" ] || fail "run it as yourself, not as root"
. /etc/os-release
[ -e /proc/driver/nvidia/version ] || nvidia= 
[ ! -e /proc/driver/nvidia/version ] || nvidia=1
if [ -n "$share" ] && [ -z "$nvidia" ] && [ -z "${ANYWIN_FORCE_SERVER:-}" ]; then
  share=
  why="Sharing needs an NVIDIA graphics card with its own driver, and there is none here."
fi
case " ${ID:-} ${ID_LIKE:-} " in
  *" arch "*) install="sudo pacman -S --needed"; flag=--noconfirm
    client="base-devel gtk4 ffmpeg libva libdrm libpulse opus zlib qrencode"
    server="wlroots0.20 wayland wayland-protocols libxkbcommon pixman libxcb xcb-util-wm mesa xorg-xwayland python librsvg imagemagick" ;;
  *" fedora "*) install="sudo dnf install"; flag=-y
    client="gcc make pkgconf-pkg-config gtk4-devel ffmpeg-devel libva-devel libdrm-devel pulseaudio-libs-devel opus-devel zlib-devel qrencode-devel qrencode"
    server="wlroots-devel wayland-devel wayland-protocols-devel libxkbcommon-devel pixman-devel libxcb-devel xcb-util-wm-devel mesa-libgbm-devel xorg-x11-server-Xwayland python3 librsvg2-tools ImageMagick"
    # Fedora's own FFmpeg leaves out HEVC, the video AnyWin sends.
    install="$install --allowerasing"
    rpm -q rpmfusion-free-release >/dev/null 2>&1 || fail "needs the full FFmpeg, from RPM Fusion. Add it, then run this again:

  sudo dnf install https://mirrors.rpmfusion.org/free/fedora/rpmfusion-free-release-${VERSION_ID}.noarch.rpm" ;;
  *" debian "*|*" ubuntu "*) install="sudo apt-get install"; flag=-y
    client="build-essential pkg-config libgtk-4-dev libavcodec-dev libavutil-dev libva-dev libdrm-dev libpulse-dev libopus-dev zlib1g-dev libqrencode-dev qrencode"
    server="libwlroots-0.20-dev libwayland-dev wayland-protocols libxkbcommon-dev libpixman-1-dev libxcb1-dev libxcb-ewmh-dev libxcb-icccm4-dev libgbm-dev xwayland python3 librsvg2-bin imagemagick"
    if [ -n "$share" ] && ! apt-cache show libwlroots-0.20-dev >/dev/null 2>&1; then share= why="Sharing needs wlroots 0.20, which ${PRETTY_NAME:-this system} doesn't have yet."; fi ;;
  *) install= client= server= ;;
esac
have() { command -v cc >/dev/null && command -v make >/dev/null && command -v pkg-config >/dev/null && pkg-config --exists $(sed -n 's/^\(SCREEN_\)\{0,1\}PKGS = //p' "$1"); }

get anywin-linux.tar.gz "$tmp/a.tgz"
tar -xzf "$tmp/a.tgz" -C "$tmp"
src=$tmp/anywin
need() { ! have "$src/linux/Makefile" || { [ -n "$share" ] && { ! have "$src/server/Makefile" || ! command -v wayland-scanner >/dev/null || ! pkg-config --exists wayland-protocols; }; }; }
if need; then
  [ -n "$install" ] || fail "doesn't know the package names of ${PRETTY_NAME:-this system}. It needs a C compiler, make, pkg-config, the libraries in the PKGS lines of linux/Makefile and server/Makefile, and wayland-protocols."
  packages=$client${share:+ $server}
  [ "$(id -u)" != 0 ] || install=${install#sudo }
  say "AnyWin needs some packages:" "" "  $install $packages" ""
  ask "Install them now?" || fail "install them, then run this again"
  $install $flag $packages < /dev/null || fail "the packages didn't install"
  ! need || fail "some libraries are still missing or too old"
fi

say "Building AnyWin…"
make -s -C "$src/linux" -j"$(nproc)" install > "$tmp/log" 2>&1 || { tail -20 "$tmp/log" >&2; fail "the app didn't build"; }
"$bin/anywin" --check || fail "this system's FFmpeg can't play HEVC video, which AnyWin sends"
if [ -n "$share" ] && ! "$bin/anywin" --check-server; then share= why="Sharing needs an FFmpeg with NVIDIA encoding (hevc_nvenc), and this system's hasn't got it."; fi
command -v gtk-update-icon-cache >/dev/null && gtk-update-icon-cache -qtf "$HOME/.local/share/icons/hicolor" 2>/dev/null || true
if [ -n "$share" ]; then
  make -s -C "$src/server" -j"$(nproc)" install > "$tmp/log" 2>&1 || { tail -20 "$tmp/log" >&2; fail "the part that shares apps didn't build"; }
fi
say "Installed. Open AnyWin from your app launcher to use other computers' apps here."
command -v tailscale >/dev/null || say "It needs Tailscale too: https://tailscale.com/download"
case ":$PATH:" in *":$bin:"*) ;; *) say "Its commands are in $bin, which isn't in your PATH." ;; esac
if [ -z "$share" ]; then
  [ -z "${why:-}" ] || say "This computer's own apps can't be opened elsewhere. $why"
  exit 0
fi
if systemctl --user is-active -q anywin; then
  say "Apps are open in the AnyWin that was running, so it goes on. To change to the new one, which closes them: systemctl --user restart anywin"
  exit 0
fi
systemctl --user enable --now anywin || fail "can't start its service"
loginctl enable-linger 2>/dev/null || say "It runs while you are logged in. For always: sudo loginctl enable-linger $(id -un)"
if ! command -v tailscale >/dev/null || [ -z "$(tailscale ip -4 2>/dev/null)" ]; then
  say "Once Tailscale is connected here, run anywin-pair. It shows the code that connects your other devices."
  exit 0
fi
say "" "This computer's apps can now be opened on your other devices:" ""
"$bin/anywin-pair"
