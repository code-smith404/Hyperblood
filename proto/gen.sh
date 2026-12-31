#!/bin/sh
# gen.sh — regenerate the wlroots protocol headers that Debian's libwlroots-dev
# does not ship. Run once before `blood build`/`blood run`; needs wayland-scanner
# and wayland-protocols (both standard packages). Output: headers next to this script.
set -eu
cd "$(dirname "$0")"
P=/usr/share/wayland-protocols
gen() { wayland-scanner server-header "$1" "$2"; }
gen "$P/stable/xdg-shell/xdg-shell.xml" xdg-shell-protocol.h
gen "$P/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml" pointer-constraints-unstable-v1-protocol.h
gen "$P/unstable/tablet/tablet-unstable-v2.xml" tablet-unstable-v2-protocol.h
gen "$P/unstable/fullscreen-shell/fullscreen-shell-unstable-v1.xml" fullscreen-shell-unstable-v1-protocol.h
gen "$P/unstable/xdg-output/xdg-output-unstable-v1.xml" xdg-output-unstable-v1-protocol.h
gen "$P/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml" xdg-decoration-unstable-v1-protocol.h
gen "$P/unstable/relative-pointer/relative-pointer-unstable-v1.xml" relative-pointer-unstable-v1-protocol.h
gen "$P/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml" linux-dmabuf-unstable-v1-protocol.h
gen "$P/stable/presentation-time/presentation-time.xml" presentation-time-protocol.h
gen "$P/stable/viewporter/viewporter.xml" viewporter-protocol.h
gen "$P/unstable/primary-selection/primary-selection-unstable-v1.xml" primary-selection-unstable-v1-protocol.h
gen "$P/unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml" keyboard-shortcuts-inhibit-unstable-v1-protocol.h
gen "$P/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml" idle-inhibit-unstable-v1-protocol.h
gen "$P/staging/xdg-activation/xdg-activation-v1.xml" xdg-activation-v1-protocol.h
gen "$P/staging/fractional-scale/fractional-scale-v1.xml" fractional-scale-v1-protocol.h
gen "$P/staging/single-pixel-buffer/single-pixel-buffer-v1.xml" single-pixel-buffer-v1-protocol.h
gen "$P/staging/tearing-control/tearing-control-v1.xml" tearing-control-v1-protocol.h
gen "$P/staging/content-type/content-type-v1.xml" content-type-v1-protocol.h
# wlroots' own test protocols (vendored as XML from wlroots 0.15.1), used by tools/vpointer.c
gen "$(pwd)/wlr-virtual-pointer-unstable-v1.xml" wlr-virtual-pointer-unstable-v1-protocol.h
gen "$(pwd)/wlr-virtual-keyboard-unstable-v1.xml" wlr-virtual-keyboard-unstable-v1-protocol.h
# layer shell: bundled with wlroots (bars, launchers, wallpapers)
gen "$(pwd)/wlr-layer-shell-unstable-v1.xml" wlr-layer-shell-unstable-v1-protocol.h
