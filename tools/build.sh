#!/bin/sh
# build.sh — build the test clients: vpointer (virtual pointer/keyboard), vlayer (layer shell)
# and vwin (xdg toplevel with a popup).
# Needs wayland-scanner, wayland-client and xkbcommon (dev packages). Run ./proto/gen.sh first.
# pkg-config output is a list of flags and has to be word-split.
# shellcheck disable=SC2046
set -eu
cd "$(dirname "$0")/.."
G=tools/gen
mkdir -p "$G"
wayland-scanner client-header proto/wlr-virtual-pointer-unstable-v1.xml "$G/wlr-virtual-pointer-unstable-v1-client-protocol.h"
wayland-scanner private-code proto/wlr-virtual-pointer-unstable-v1.xml "$G/wlr-virtual-pointer-unstable-v1.c"
wayland-scanner client-header proto/wlr-virtual-keyboard-unstable-v1.xml "$G/virtual-keyboard-unstable-v1-client-protocol.h"
wayland-scanner private-code proto/wlr-virtual-keyboard-unstable-v1.xml "$G/virtual-keyboard-unstable-v1.c"
cc -O1 -Wall -Wextra tools/vpointer.c \
	"$G/wlr-virtual-pointer-unstable-v1.c" "$G/virtual-keyboard-unstable-v1.c" \
	-I"$G" $(pkg-config --cflags --libs wayland-client xkbcommon) -o "$G/vpointer"
echo "built $G/vpointer"
# vlayer — layer-shell test client (bars, launchers, prompts)
wayland-scanner client-header proto/wlr-layer-shell-unstable-v1.xml "$G/wlr-layer-shell-unstable-v1-client-protocol.h"
wayland-scanner private-code proto/wlr-layer-shell-unstable-v1.xml "$G/wlr-layer-shell-unstable-v1.c"
# the layer-shell protocol header mentions xdg_popup, so its code is needed to link
wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml "$G/xdg-shell-client-protocol.h"
wayland-scanner private-code /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml "$G/xdg-shell-protocol.c"
cc -O1 -Wall -Wextra tools/vlayer.c \
	"$G/wlr-layer-shell-unstable-v1.c" "$G/xdg-shell-protocol.c" \
	-I"$G" $(pkg-config --cflags --libs wayland-client) -o "$G/vlayer"
echo "built $G/vlayer"
# vwin — application window (xdg toplevel) test client with a popup
cc -O1 -Wall -Wextra tools/vwin.c "$G/xdg-shell-protocol.c" \
	-I"$G" $(pkg-config --cflags --libs wayland-client) -o "$G/vwin"
echo "built $G/vwin"
