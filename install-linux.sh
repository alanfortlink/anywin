#!/bin/bash
# Build and install the AnyWin client on this Linux computer. Each HOST (from ~/.ssh/config) is added to its list.
set -euo pipefail
cd "$(dirname "$0")/linux"
missing=
for p in gtk4 gtk4-wayland libavcodec libavutil libva libdrm libpulse opus zlib libqrencode; do pkg-config --exists "$p" || missing+=" $p"; done
if ! command -v make >/dev/null || ! command -v cc >/dev/null || [[ -n $missing ]]; then
  echo "Missing:${missing:- a C compiler or make}"
  echo "On Arch: sudo pacman -S --needed base-devel gtk4 ffmpeg libva libdrm libpulse opus zlib qrencode"
  exit 1
fi
make -s -j"$(nproc)" install
gtk-update-icon-cache -qtf ~/.local/share/icons/hicolor 2>/dev/null || true
if [[ $# -gt 0 ]]; then ~/.local/bin/anywin --add "$@"; fi
echo "Installed. Open AnyWin from your app launcher."
