#!/bin/sh
# Writes the Wayland code that screen.c needs into build/screen.
set -e
P=$(pkg-config --variable=pkgdatadir wayland-protocols)
mkdir -p build/screen
for x in \
    "$P/stable/xdg-shell/xdg-shell.xml" \
    "$P/stable/viewporter/viewporter.xml" \
    "$P/stable/linux-dmabuf/linux-dmabuf-v1.xml" \
    "$P/stable/tablet/tablet-v2.xml" \
    "$P/staging/cursor-shape/cursor-shape-v1.xml" \
    "$P/staging/single-pixel-buffer/single-pixel-buffer-v1.xml" \
    "$P/staging/ext-data-control/ext-data-control-v1.xml" \
    "$P/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml" \
    "$P/staging/ext-image-capture-source/ext-image-capture-source-v1.xml" \
    "$P/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml" \
    protocols/virtual-input.xml
do
    n=build/screen/$(basename "$x" .xml)
    wayland-scanner client-header "$x" "$n-client.h"
    wayland-scanner private-code "$x" "$n.c"
done
