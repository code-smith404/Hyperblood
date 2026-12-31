# hyprblood

A Hyprland-style Wayland desktop environment written in [Blood](https://bloodlang.dev): a
wlroots compositor whose window-management policy lives in `.blood` files.

![Three foot terminals tiled by hyprblood on a headless output](artifacts/headless-3-terminals.png)

| File | What it does |
| --- | --- |
| `layout.blood` | Pure tiling geometry: master-stack split, 6 px gaps, overlap test. No FFI. |
| `compositor.blood` | **All policy in Blood**: window table, focus, workspaces 1–9, fullscreen, keymap, pointer grabs, and the ten `@export` handlers the bridge calls. |
| `main.blood` | The `Hub` extern service (one `fn` per C helper) and `run_session`. |
| `tests.blood` | 11 `blood test` cases for layout, keybindings, digits, fullscreen, the window table and workspace counts. |
| `bridge.c` | Thin binding over wlroots 0.15: display, backend, renderer, scene, xdg-shell, seat, cursor, keyboard/xkb, plus screencopy, xdg-output and the virtual keyboard/pointer protocols. It has **no layout, focus, workspace or keybinding logic**; it reports events into Blood by calling the exported handlers. |
| `proto/gen.sh` | Regenerates the protocol headers Debian's `libwlroots-dev` does not ship (checks in 20 generated `*-protocol.h` files). |
| `proto/wlr-virtual-*.xml` | Vendored wlroots 0.15.1 test-protocol XML for virtual pointer and virtual keyboard. |
| `tools/vpointer.c`, `tools/build.sh` | Test client that drives the virtual pointer + virtual keyboard (move, click, SUPER+drag) so grabs can be verified on a headless output. |

## How the two halves talk

```
wlroots signal ──► bridge.c listener ──► hb_blood_* (Blood @export, gets State*)
                                              │  decides (layout.blood / compositor.blood)
                                              ▼
                                        Hub.fn(...) (extern service) ──► wlroots call
```

`State` is a flat `@repr(C)` struct passed to the bridge once; every handler edits it in
place, so no globals are needed. Screenshots in `artifacts/` were captured from the running
compositor with `grim` (wlr-screencopy).

## Keys (SUPER = LOGO, matched by XKB keysym, like Hyprland's `bind = SUPER, KEY, action`)

| Binding | Action |
| --- | --- |
| `SUPER + Return` | spawn a terminal (`foot`) |
| `SUPER + Q`, `SUPER + C` | close the focused window (`killactive`) |
| `SUPER + J` / `SUPER + K` | focus the next / previous window on this workspace |
| `SUPER + F` | toggle fullscreen for the focused window (`fullscreen, 0`) |
| `SUPER + 1..9` | switch to workspace 1..9 |
| `SUPER + Shift + 1..9` | move the focused window to workspace 1..9 and follow it |
| `SUPER + Shift + Q`, `SUPER + Escape` | quit |
| `SUPER + left drag` | move a window (it leaves the tiling and floats) |
| `SUPER + right drag` | resize from the corner nearest the cursor |

Tiled windows use a master-stack: window 0 is the master on the left (3/5 of the usable
width, full height), the rest stack in a column on the right. Floating windows keep their own
geometry, a fullscreen window covers the whole output and hides the rest of its workspace,
and windows on other workspaces are parked off-screen.

## Build and run

Dependencies (Debian/Ubuntu):

```sh
sudo apt-get install -y clang-16 libwlroots-dev libwayland-dev libxkbcommon-dev \
    wayland-protocols libdrm-dev libpixman-1-dev
# optional: foot wayland-utils grim wtype
```

Then, with the Blood toolchain on `PATH`:

```sh
export BLOOD_CC=clang-16
./proto/gen.sh          # once; needs wayland-scanner + wayland-protocols
blood test              # 11/11
blood check && blood lint
blood build             # produces ./hyprblood
```

Run on real hardware (DRM + libinput) simply as `./hyprblood`. To try it without a GPU
or seat, as in the screenshots:

```sh
export XDG_RUNTIME_DIR=/tmp/xdg && mkdir -p $XDG_RUNTIME_DIR && chmod 700 $XDG_RUNTIME_DIR
WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1 ./hyprblood &
export WAYLAND_DISPLAY=wayland-0
foot &                       # any xdg-shell client tiles automatically
grim /tmp/shot.png           # wlr-screencopy works; xdg-output and virtual keyboard/pointer are enabled
wtype -M logo -k j -m logo   # inject SUPER+J through the virtual keyboard
```

To exercise the pointer grabs on a headless output, build the test client once
(`./tools/build.sh` → `tools/gen/vpointer`) and drive the compositor with it:

```sh
./tools/gen/vpointer click none left 300 300              # plain click: focus the window under the cursor
./tools/gen/vpointer drag logo left 300 300 700 500       # SUPER + left drag: float + move
./tools/gen/vpointer drag logo right 800 400 1000 600     # SUPER + right drag: resize from nearest corner
```

`drag` holds SUPER (via `zwp_virtual_keyboard_v1`), presses the button at the start point,
moves in small steps and releases. The client has to send modifier state itself because
wlroots 0.15's virtual keyboard does not update xkb state from key events.

## What was verified

- `blood test` 11/11, `blood check` ok, `blood lint` 0 findings.
- Headless 1280x720 output, real `foot` clients: three terminals tiled master-left
  (6,6 757×708) with two stacked right (769,6 and 769,363, 505×351 each), see
  `artifacts/headless-3-terminals.png`.
- Killing the middle client unmaps/destroys it and the remaining two reflow to master
  757×708 + stack 505×708 (`artifacts/headless-2-terminals.png`).
- Keys injected with the `wlr-virtual-keyboard` protocol: `SUPER+J` cycles focus,
  `SUPER+2` switches to an empty workspace (`artifacts/headless-workspace-2-empty.png` is
  all black), `SUPER+Return` spawns `foot` on that workspace and tiles it, `SUPER+Q` closes
  the focused window and the next one takes focus, `SUPER+Shift+Q` quits the display loop
  cleanly.
- `SUPER+F` toggles fullscreen live: the focused window covers the full 1280×720 output
  without decorations (`artifacts/headless-fullscreen.png`) and toggling again restores
  the tiling (`artifacts/headless-fullscreen-off.png`).
- Pointer grabs via `tools/gen/vpointer`: a plain click forwards to the client; `SUPER+left
  drag` floats the master at +400,+200 and reflows the other window into the master tile
  (`artifacts/headless-drag-move.png`); `SUPER+right drag` resizes the floating window from
  the nearest corner in 200 px steps down to 957×508 at (406,406) and the tiled window
  stays put on release (`artifacts/headless-drag-resize.png`).

## Not done yet (honest limits)

- Client-initiated `request_move` / `request_resize` (e.g. dragging a client's own title
  bar or edge) are wired to the same grab code but not exercised live, since `foot` does
  not send them.
- Everything that makes Hyprland Hyprland beyond tiling is still open: layer-shell (bars,
  wallpapers, rofi-class launchers), XWayland, maximize, animations, per-window rules,
  multiple outputs, config reload, input configuration, idle/session-lock.
- The C bridge hard-codes a single output origin (0,0) and a 25/600 key repeat.
- The keymap is a small fixed table in `compositor.blood`; there is no config file yet.
