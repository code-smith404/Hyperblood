#!/bin/sh
# build.sh — build the virtual pointer/keyboard test client (tools/gen/vpointer).
# Needs wayland-scanner, wayland-client and xkbcommon (dev packages). Run ./proto/gen.sh first.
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
