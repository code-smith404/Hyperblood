# hyprblood

A Hyprland-style Wayland desktop environment written in [Blood](https://bloodlang.dev): a
wlroots compositor whose window-management policy lives in `.blood` files.

![Three foot terminals tiled by hyprblood on a headless output](artifacts/headless-3-terminals.png)

| File | What it does |
| --- | --- |
| `layout.blood` | Pure tiling geometry: master-stack split, 6 px gaps, overlap test. No FFI. |
| `layers.blood` | Pure layer-shell policy: anchors, margins, exclusive zones, strut maths and where a bar, panel, launcher or wallpaper goes (`layer_box`). No FFI. |
| `compositor.blood` | **All policy in Blood**: window table, focus, workspaces 1–9, fullscreen, keymap, pointer grabs, layer placement, usable-area struts and closing layers (`closed`), and the fifteen `@export` handlers the bridge calls. |
| `main.blood` | The `Hub` extern service (one `fn` per C helper) and `run_session`. |
| `tests.blood` | 21 `blood test` cases for layout, keybindings, digits, fullscreen, the window table, workspace counts and layer-shell placement. |
| `bridge.c` | Thin binding over wlroots 0.15: display, backend, renderer, scene trees, xdg-shell (views and popups), layer-shell (surfaces, popups, `closed`), seat, cursor, keyboard/xkb, plus screencopy, xdg-output and the virtual keyboard/pointer protocols. It has **no layout, focus, workspace, keybinding or layer-placement logic**; it reads wlroots state into structs and calls the exported handlers. |
| `proto/gen.sh` | Regenerates the protocol headers Debian's `libwlroots-dev` does not ship (checks in 21 generated `*-protocol.h` files). |
| `proto/wlr-virtual-*.xml`, `proto/wlr-layer-shell-unstable-v1.xml` | Vendored wlroots 0.15.1 protocol XML for virtual pointer/keyboard and layer-shell. |
| `tools/vpointer.c`, `tools/vlayer.c`, `tools/build.sh` | Test clients: `vpointer` drives the virtual pointer + keyboard (move, click, SUPER+drag) for grab tests; `vlayer` is a tiny layer-shell client with bar, bottom, corner, launcher, prompt and menu presets (the menu preset opens an xdg popup with a grab and exits on `closed`). |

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
| `SUPER + Q`, `SUPER + C` | close the focused window (`killactive`); while a layer surface holds the keyboard (launcher, prompt, menu) it asks that layer to close instead |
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

## Layer-shell surfaces (bars, launchers, wallpapers)

`zwlr_layer_shell_v1` is implemented the way a full desktop needs it, with the placement
policy in Blood:

![Bars on the top and bottom layers shrink the tiling; a corner overlay and a navy wallpaper behind](artifacts/layers-bars.png)

- **Stacking order** is four scene trees created by the bridge in back-to-front order:
  background → bottom → tiled/floating windows → top → overlay. A layer surface lives in the
  tree of its layer; a bar on `top` or `overlay` draws over windows, a wallpaper on
  `background` draws under them.
- **Placement** (`layer_box` in `layers.blood`): anchors pin a surface to an edge or centre
  it; margins inset it; a surface anchored to both opposite edges stretches. Fixed sizes
  are clamped to the room left. `exclusive_zone = -1` (wallpapers) ignores struts and is
  laid out against the whole output.
- **Exclusive zones**: after all surfaces of a layer are placed, the positive exclusive
  zones of mapped surfaces on that layer shrink the usable area used by the layers above.
  The reserve includes the margin on the reserved edge, and only edges the protocol honours
  count (one edge, or that edge plus both perpendicular ones). A zone that would leave no
  room at all is ignored, so tiling can never collapse. `arrange_layers` re-tiles the
  workspace whenever the usable area changes — a bar appearing or going away resizes the
  windows right away. Fullscreen still covers the whole output, bars included.
- **Keyboard**: `none` surfaces never take the keyboard; an `exclusive` surface (a launcher)
  takes it when it maps; an `on_demand` surface takes it on a plain click inside it. While a
  layer has the keyboard, SUPER bindings still work; clicking a window, or the layer
  unmapping/destroying, hands the keyboard back to the focused window.
- **Popups (menus, tooltips)**: an `xdg_popup` handed to a layer surface through
  `zwlr_layer_surface_v1.get_popup` (the way bars open menus) becomes a child of that
  layer's scene node, positioned by wlroots at the positioner's geometry relative to the
  layer surface — a menu anchored below a bar lands below the bar and moves with it. The
  bridge does not touch `wlr_xdg_surface_from_wlr_surface` on a non-xdg parent (wlroots
  asserts there); pointer hit-testing finds the popup surface, `hb_layer_at` walks a popup
  back up to its layer, and wlroots' popup grab handles dismissal: a press inside the popup
  reaches the client, a press outside ends the grab and sends `popup_done`.
- **Closed**: `SUPER+Q` while a layer holds the keyboard sends that layer the protocol's
  `closed` event (it closes the launcher/menu, not the window underneath), and on quit every
  layer surface is sent `closed` before the display is flushed and torn down, so bars and
  launchers exit cleanly. `vlayer` destroys its surface and exits on `closed`.

![A bar menu: an xdg popup on the top layer below its bar button, with the wallpaper and tiled terminals behind](artifacts/layers-popup.png)

![An exclusive-keyboard launcher on the overlay layer, centred over the tiled terminals](artifacts/layers-launcher.png)

Try it headless: `swaybg -c '#1d3557' &` for a wallpaper, then
`./tools/gen/vlayer bar &`, `./tools/gen/vlayer bottom &`, `./tools/gen/vlayer corner &`,
`./tools/gen/vlayer launcher &`, `./tools/gen/vlayer prompt &` or `./tools/gen/vlayer menu &`.
Click the left mouse button on the `menu` button to open its popup
(`./tools/gen/vpointer click none left 90 16`), click inside the popup for an item, click
outside to dismiss it, and press `SUPER+Q` while the menu or a launcher holds the keyboard to
send it `closed` (`wtype -M logo -k q -m logo`).

## Build and run

Dependencies (Debian/Ubuntu):

```sh
sudo apt-get install -y clang-16 libwlroots-dev libwayland-dev libxkbcommon-dev \
    wayland-protocols libdrm-dev libpixman-1-dev
# optional: foot wayland-utils grim wtype swaybg
```

Then, with the Blood toolchain on `PATH`:

```sh
export BLOOD_CC=clang-16
./proto/gen.sh          # once; needs wayland-scanner + wayland-protocols
blood test              # 21/21
blood check && blood lint
blood build             # produces ./hyprblood
```

`blood-lint.json` allows `large_copy_struct` for the 80-byte `LayerSlot` table (32 fixed
slots, copied by value, which keeps the layer table code simple).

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

To exercise the pointer grabs on a headless output, build the test clients once
(`./tools/build.sh` → `tools/gen/vpointer` and `tools/gen/vlayer`) and drive the
compositor with them:

```sh
./tools/gen/vpointer click none left 300 300              # plain click: focus the window under the cursor
./tools/gen/vpointer drag logo left 300 300 700 500       # SUPER + left drag: float + move
./tools/gen/vpointer drag logo right 800 400 1000 600     # SUPER + right drag: resize from nearest corner
```

`drag` holds SUPER (via `zwp_virtual_keyboard_v1`), presses the button at the start point,
moves in small steps and releases. The client has to send modifier state itself because
wlroots 0.15's virtual keyboard does not update xkb state from key events.

## What was verified

- `blood test` 21/21, `blood check` ok, `blood lint` 0 findings.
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
- Layer shell live on headless, with `swaybg` and `tools/gen/vlayer`:
  - `swaybg -c '#1d3557'` maps on the background layer with exclusive zone -1: it fills the
    whole output and shows through the 6 px gaps and around the windows
    (`artifacts/layers-bars.png` has the navy wallpaper behind everything).
  - A top bar (top layer, top|left|right, exclusive 30, 1280×30) and a bottom bar
    (exclusive 40, 1280×40) shrink the usable area to y=30, h=650: both `foot` windows
    re-tile to (6,36) 757×638 and (769,36) 505×638, bottom edge at y=674, clear of the
    bottom bar at y=680 (`artifacts/layers-bars.png`).
  - A corner overlay (top|right, 120×80, margin 8, exclusive 0) lands at (1152,8) above the
    top bar and the stack window without reserving space (`artifacts/layers-bars.png`).
  - Killing the bars logs `layer surface unmapped` / `destroyed` and the windows reflow
    straight back to (6,6) 757×708 and (769,6) 505×708 — verified by a follow-up `grim`.
  - An exclusive-keyboard launcher (overlay, centred 400×300) gets `keyboard enter` on map
    and receives the keys typed with `wtype` (`artifacts/layers-launcher.png`).
  - An on-demand prompt gets no keyboard on map; a plain click inside it gives it the
    keyboard and keys arrive; clicking a window underneath logs `keyboard leave` and the
    keyboard returns to the window. Killing a focused-keyboard layer also logs unmap and
    destroy and restores focus.
  - Layer-surface popups, with `vlayer menu`: clicking the 180×32 bar button opens an
    `xdg_popup` (200×140, created with `xdg_surface.get_popup(NULL, positioner)` and
    `zwlr_layer_surface_v1.get_popup`, with an `xdg_popup.grab`). The client logs
    `popup configure at 0,32 200x140` and `popup mapped 200x140`; `grim` shows the menu at
    (0,32)–(200,172), below the button and above the tiled terminals
    (`artifacts/layers-popup.png`). Moving the pointer into it logs
    `pointer enter popup at 100,68` (screen 100,100 minus the popup origin) and a click
    there logs `button ... on popup` and `menu item clicked at 100,68`; keys typed with
    `wtype` reach the client while the popup is open. Clicking a window outside the popup
    logs `pointer leave popup` and `popup done` and the popup disappears; the layer stays.
  - `SUPER+Q` while the menu layer holds the keyboard logs `asked layer surface to close`
    in the compositor and `closed by compositor` in the client, which destroys its surface
    and exits (compositor logs unmap/destroy); both terminals stay open and the tiling
    returns to full height. `SUPER+Shift+Q` sends `closed` to every layer (bar, corner and
    menu all logged `closed by compositor`) and the compositor exits.

## Not done yet (honest limits)

- Client-initiated `request_move` / `request_resize` (e.g. dragging a client's own title
  bar or edge) are wired to the same grab code but not exercised live, since `foot` does
  not send them.
- Layer shell is deliberately minimal beyond the placement policy: popups are placed from
  the client's positioner only (no flipping/sliding to keep them on-screen, no
  `xdg_popup.reposition`), dismissal on an outside click relies on the client taking an
  `xdg_popup.grab` (non-grabbing popups stay until their client closes them), there is no
  session-lock or `set_layer`-specific handling (a changed layer is reparented on commit),
  and layer surfaces are placed on the single output only.
- Everything that makes Hyprland Hyprland beyond tiling is still open: XWayland, maximize,
  animations, per-window rules, multiple outputs, config reload, input configuration,
  idle/session-lock.
- The C bridge hard-codes a single output origin (0,0) and a 25/600 key repeat.
- The keymap is a small fixed table in `compositor.blood`; there is no config file yet.
