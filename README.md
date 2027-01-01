# hyprblood

<p align="center"><img src="artifacts/logo.webp" alt="Hyprblood logo" width="160"></p>

A Hyprland-style Wayland desktop environment written in [Blood](https://bloodlang.dev): a
wlroots compositor whose window-management policy lives in `.blood` files.

![HyperBlood's default desktop: three foot terminals tiled with crimson and grey focus borders, a dark red wallpaper and a slim top bar](artifacts/default-desktop.png)

*Captured from the running compositor with `grim` (headless 1280×720) on a plain first launch — no
config file and no manual add-ons: hyprblood starts its default bar and wallpaper itself, and three
`foot` shells show `fastfetch`, the repository listing and `git status` / `uname -sr`. With a
config file that starts no bar or wallpaper the compositor looks like
`artifacts/headless-3-terminals.png`.*

| File | What it does |
| --- | --- |
| `layout.blood` | Pure tiling geometry: master-stack split, 10 px gaps, overlap test. No FFI. |
| `layers.blood` | Pure layer-shell policy: anchors, margins, exclusive zones, strut maths and where a bar, panel, launcher or wallpaper goes (`layer_box`). No FFI. |
| `popups.blood` | Pure popup policy: positioner anchor/gravity geometry, flip/slide/resize constraints, the popup table helpers and the inside-popup hit test. No FFI. |
| `compositor.blood` | **All policy in Blood**: window table, focus, workspaces 1–9, fullscreen, keymap, pointer grabs, layer placement, usable-area struts, popup placement/repositioning/outside-click dismissal, closing layers (`closed`), and the `@export` handlers the bridge calls. |
| `install.sh` | Quick installer for the online one-liner: system dependencies, Blood toolchain if missing, wlroots 0.15.1 built into the bundle when the system has none (Arch, Fedora, rolling distros), clone, protocol headers, `blood build`, then `~/.local/opt/hyperblood/` (binary + `defaults/`, plus `wlroots/` with a `cc` compiler wrapper when bundled) and a `bin/hyprblood` symlink or loader wrapper. POSIX `sh`, flags `--prefix`, `--ref`, `--no-deps`, `--no-optional`, `--build-wlroots`. |
| `main.blood` | The `Hub` extern service (one `fn` per C helper) and `run_session`, which loads the config, starts `exec-once`, and launches the default look (`defaults/start.sh` next to the binary) when no config file exists. |
| `tests.blood` | 44 `blood test` cases for layout, keybindings, digits, fullscreen, the window table, workspace counts, per-workspace focus memory, layer-shell placement and popup placement/constraints. |
| `defaults/` | The out-of-the-box look: `wallpaper.png` (dark-red gradient with the logo watermark), `waybar/config.jsonc` + `style.css` (the 35 px top bar), `start.sh` (run by hyprblood when there is no config file), `wofi.sh` + `wofi/config` + `wofi/style.css` (the launcher in the same theme, used by the default `SUPER+D` unless you have your own `~/.config/wofi`), a complete commented `config.lua`, and optional terminal themes — `foot/foot.ini`, `fastfetch/config.jsonc` — to copy into `~/.config`. |
| `bridge.c` | Thin binding over wlroots 0.15: display, backend, renderer, scene trees, xdg-shell (views and popups, `reposition` on xdg-shell v3), layer-shell (surfaces, popups, `closed`), seat, cursor, keyboard/xkb, plus screencopy, xdg-output and the virtual keyboard/pointer protocols, the Lua 5.4 pass that turns `config.lua` into plain config text (`hb_lua_config`), and small helpers like `hb_exe_dir`, `hb_status_ws` and `hb_spawn_bytes`. It has **no layout, focus, workspace, keybinding, layer-placement or popup-placement logic**; it reads wlroots state into structs and calls the exported handlers. |
| `proto/gen.sh` | Regenerates the protocol headers Debian's `libwlroots-dev` does not ship (checks in 21 generated `*-protocol.h` files). |
| `proto/wlr-virtual-*.xml`, `proto/wlr-layer-shell-unstable-v1.xml` | Vendored wlroots 0.15.1 protocol XML for virtual pointer/keyboard and layer-shell. |
| `tools/vpointer.c`, `tools/vlayer.c`, `tools/vwin.c`, `tools/build.sh` | Test clients: `vpointer` drives the virtual pointer + keyboard (move, click, SUPER+drag, key taps with or without SUPER) for grab and keybinding tests; `vlayer` is a tiny layer-shell client with bar, bottom, corner, launcher, prompt, menu, nograb, flip, slide and reposition presets (the menu presets open an xdg popup and exit on `closed`; flip/slide test constraints, reposition tests `xdg_popup.reposition`, nograb tests dismissal without a grab); `vwin` is a plain application window (xdg toplevel) whose left click opens an xdg popup on the window (presets `menu`, `flip`, `nograb`, `reposition`; `move` and `resize` ask the compositor to start an interactive move/resize, the way a client-side title bar does). |

## Default look

Out of the box hyprblood draws its own window frame, starts its bar and wallpaper, and already
looks finished on the first launch:

- **Bar and wallpaper on first launch** — when no config file exists hyprblood runs
  `defaults/start.sh` from the directory next to the binary: `swaybg` puts the dark-red gradient
  wallpaper (`defaults/wallpaper.png`) on the background layer and `waybar` draws the 35 px top
  bar (`HYPRBLOOD`, clock, `master-stack · workspace N`, CPU, RAM, date) from
  `defaults/waybar/`. Both programs are optional — when one is missing the compositor keeps its
  backdrop or no bar. The workspace number is published by hyprblood itself
  (`$XDG_RUNTIME_DIR/hyprblood-ws`, rewritten on every switch), so the bar follows `SUPER+1..9`.
  A config file (`config` or `config.lua`) replaces this: start the bar and wallpaper with
  `exec_once` if you want them with your own keymap.
- **Launcher** — the default `SUPER+D` runs `sh "$HYPRBLOOD_DEFAULTS/wofi.sh"`. hyprblood exports
  `HYPRBLOOD_DEFAULTS` (the `defaults/` folder next to the binary) to every child it starts, so
  the launcher loads `defaults/wofi/config` + `style.css` — the same near-black card, `#26262c`
  rules and crimson `#dc2626` selection as the bar and focus border — without copying anything. If
  `$XDG_CONFIG_HOME/wofi/config` or `style.css` exists, yours wins instead.
- **Backdrop** — a near-black `#0a0a0d` rectangle sits behind everything; a wallpaper on the
  background layer (the default one, or `swaybg -i wall.png`) covers it.
- **Focus borders** — every mapped, non-fullscreen window gets a 2 px border: `#dc2626` crimson
  around the focused window, `#2f2f35` around the others. Changing focus recolours both borders
  and raises the focused window together with its frame; dragging, resizing, floating and
  moving between workspaces keep the border attached; fullscreen, unmapped and parked windows
  draw none.
- **Server-side decorations** — hyprblood answers `xdg-decoration` with `SERVER_SIDE` and draws
  no title bar. Clients such as foot therefore drop their own toolkit-coloured client-side title
  bar (foot logs `using SSD decorations`). Window closing and moving is done with hyprblood's
  keybindings or the client's own shortcuts.
- **Gaps** — 10 px around and between tiled windows by default; `gaps = 0..64` in the config
  file changes it.

## Screenshots

All captures are real `grim` grabs from the running compositor on a headless 1280×720 output. The
desktop shots are a plain first session: no config file, so hyprblood starts the bar and wallpaper
from `defaults/` itself, three plain `foot` shells were opened with `SUPER+Return` and the commands
were typed with `wtype`. The bare shots use a `config.lua` without `exec_once`, which leaves the
compositor on its own.

| | |
| :--: | :--: |
| ![Desktop: three tiled foot terminals showing fastfetch, ls and git status, crimson focus border, slim top bar and dark red wallpaper](artifacts/default-desktop.png) | ![Bare defaults: three tiled foot terminals on a near-black backdrop, crimson and grey borders, no bar or wallpaper](artifacts/headless-3-terminals.png) |
| **Desktop** — the built-in default look: default bar and wallpaper, `fastfetch`, `ls`, `git status` / `uname -sr` | **Bare compositor** — a config without `exec_once`: `#0a0a0d` backdrop, 10 px gaps, focus borders, no title bars |
| ![Floating terminal with a crimson border over two tiled terminals](artifacts/floating-terminal.png) | ![wofi launcher on the overlay layer over the desktop, with "foot" typed in](artifacts/launcher.png) |
| **Floating** — `SUPER+V`: the `fastfetch` terminal floats above the other two | **Launcher** — `SUPER+D`: wofi on the overlay layer with the `defaults/wofi` theme (loaded by `defaults/wofi.sh`), filtered to the real `foot` desktop entries |

Other captures in `artifacts/`:

| File | Shows |
| --- | --- |
| `headless-2-terminals.png` | master and one stacked window after the third closes |
| `headless-workspace-2-empty.png` | empty workspace 2 in the default look: wallpaper, the bar reading `workspace 2`, no windows |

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
| `SUPER + D` | open the launcher: wofi with the shipped theme (`defaults/wofi.sh`), or your own `~/.config/wofi` if present |
| `SUPER + Q`, `SUPER + C` | close the focused window (`killactive`); while a layer surface holds the keyboard (launcher, prompt, menu) it asks that layer to close instead |
| `SUPER + J` / `SUPER + K` | focus the next / previous window on this workspace |
| `SUPER + Shift + J` / `SUPER + Shift + K` | swap the focused window with the next / previous tiled window |
| `SUPER + F` | toggle fullscreen for the focused window (`fullscreen, 0`) |
| `SUPER + V` | toggle floating (float: centered 800×540 clamped to the usable area; unfloat: back into the tiling) |
| `SUPER + 1..9` | switch to workspace 1..9, refocusing the window you had focused there last |
| `SUPER + Shift + 1..9` | move the focused window to workspace 1..9 and follow it |
| `SUPER + Shift + R` | reload the config file |
| `SUPER + Shift + Q`, `SUPER + Escape` | quit |
| `SUPER + left drag` | move a window (it leaves the tiling and floats) |
| `SUPER + right drag` | resize from the corner nearest the cursor |

These are the built-in defaults. A config file can replace the whole binding table, change the
gaps and keyboard settings, and run startup commands — see Configuration below.

## Configuration

The config is read at startup and on reload from, in order:

1. `$HYPRBLOOD_CONFIG` — a path to any file; a name ending in `.lua` is read as Lua, anything
   else as the plain format
2. `$XDG_CONFIG_HOME/hyprblood/config.lua`, then `$XDG_CONFIG_HOME/hyprblood/config`
3. `$HOME/.config/hyprblood/config.lua`, then `$HOME/.config/hyprblood/config`

If none exists the built-in keymap and the default look (bar + wallpaper) are used. A config file
— plain or Lua — replaces the whole default keymap and takes over the session (no default bar or
wallpaper; add `exec_once` lines for them if you want them), so list every binding you want.
`config.lua` wins when both files exist.

### Plain config (`config`)

One `key = value` per line; `#` starts a whole-line comment, blank lines are ignored, and unknown
or malformed lines are skipped and counted (they never drop the rest of the file).

```ini
gaps = 10                       # 0..64 px between tiled windows and screen edges
kb_layout = us                  # xkb layout, variant and options
kb_variant = intl
kb_options = ctrl:nocaps
kb_repeat = 40 300              # repeat rate (keys/s) and delay (ms)

exec-once = foot -e htop        # run once when the session starts (max 8)
exec-once = swaybg -i /wall.png

bind = SUPER, Return, spawn foot
bind = SUPER, Q, close
bind = SUPER SHIFT, Q, quit
bind = SUPER, J, focus next
bind = SUPER SHIFT, J, swap next
bind = SUPER, F, fullscreen
bind = SUPER, V, float
bind = SUPER, 1, workspace 1
bind = SUPER SHIFT, 1, movetoworkspace 1
bind = SUPER SHIFT, R, reload
bind = SUPER, T, spawn foot -e htop
bind = ALT, Tab, focus next
```

- `bind = MODS, KEY, ACTION [arg]` (up to 64 bindings). Modifiers: `SUPER`/`LOGO`/`WIN`,
  `SHIFT`, `CTRL`/`CONTROL`, `ALT`, separated by spaces, `+` or `_`; at least one is required
  and modifiers must match exactly. Keys are single characters or names such as `Return`,
  `Escape`, `Tab`, `Space`, `Backspace`, `Delete`, `Home`, `End`, `Prior`, `Next`, `Left`,
  `Up`, `Right`, `Down`, `Insert`, `Print`, `Menu`, `F1`..`F12`; letter case and the shifted
  digits `!@#$%^&*(` fold to the base key. Actions: `spawn <sh command>`, `close`, `quit`,
  `focus next|prev`, `swap next|prev`, `fullscreen`, `float`, `workspace 1..9`,
  `movetoworkspace 1..9`, `reload`. A later `bind` for the same modifiers + key replaces the
  earlier one.
- `gaps`, `kb_layout`, `kb_variant`, `kb_options`, `kb_repeat` are applied at startup and on
  reload; the keymap settings are re-applied to every open keyboard, including virtual ones.
- Reload with `SUPER + Shift + R` (if bound), `kill -HUP <pid>` or `kill -USR2 <pid>`: the
  file is re-read, bindings, gaps and keyboard settings are re-applied, and the current
  workspace is re-tiled. A missing/unreadable file keeps the current settings on reload.
- Spawned commands and `exec-once` children are reaped (SIGCHLD), so they leave no zombies.

### Lua config (`config.lua`)

`config.lua` is run by Lua 5.4 at startup and on every reload. The script sets a few globals and
calls `bind` / `exec_once`; hyprblood turns the result into the same `key = value` lines the
plain file uses, so every key name, modifier and action below works unchanged — with real Lua
around them (variables, loops, conditionals, helper functions, `os.getenv`, `string`, `table`):

```lua
gaps = 12
kb_layout = "us"
kb_variant = ""
kb_options = "ctrl:nocaps"
kb_repeat = { 40, 300 }                    -- rate (keys/s), delay (ms)

exec_once("swaybg -i " .. os.getenv("HOME") .. "/wall.png")
bind("SUPER", "Return", "spawn", "foot")
bind("SUPER", "D", "spawn", 'sh "$HYPRBLOOD_DEFAULTS/wofi.sh"')   -- themed launcher
bind("SUPER", "Q", "close")
bind("SUPER, Shift+J, swap next")          -- one-string Hyprland-style line

for n = 1, 9 do                             -- workspaces without 18 hand-written lines
    bind("SUPER", tostring(n), "workspace " .. n)
    bind("SUPER SHIFT", tostring(n), "movetoworkspace " .. n)
end
```

- Globals: `gaps` (0..64), `kb_layout`, `kb_variant`, `kb_options`, `kb_repeat = { rate, delay }`.
- `bind(line)` or `bind(mods, key, action[, argument])`; `exec_once(command)` (max 8).
- A Lua error is logged with its message and line (`hyprblood: config.lua: ...: ')' expected
  ...`); the session then falls back to the built-in defaults and the default look instead of
  failing.
- `defaults/config.lua` is the complete default keymap written as Lua — copy it to
  `~/.config/hyprblood/config.lua` and edit.
- hyprblood exports `HYPRBLOOD_DEFAULTS` (the absolute path of `defaults/` next to the binary) to
  everything it spawns, so default bindings and `exec_once` commands can reach `wallpaper.png`,
  `waybar/`, `wofi/` and `wofi.sh` without hardcoding the install path.

### Common rules (both formats)

Tiled windows use a master-stack: window 0 is the master on the left (3/5 of the usable
width, full height), the rest stack in a column on the right. Floating windows keep their own
geometry, a fullscreen window covers the whole output and hides the rest of its workspace,
and windows on other workspaces are parked off-screen.

## Layer-shell surfaces (bars, launchers, wallpapers)

`zwlr_layer_shell_v1` is implemented the way a full desktop needs it, with the placement
policy in Blood:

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
- **Popups (menus, tooltips)**: an `xdg_popup` is a child of its parent's scene node —
  either a layer surface (through `zwlr_layer_surface_v1.get_popup`, the way bars open
  menus) or an application window (`xdg_surface.get_popup` with the window's
  `xdg_surface` as parent, the way toolkits open menus, combos and tooltips). It is
  positioned at the positioner's geometry relative to the parent's origin — a menu
  anchored below a bar lands below the bar, a popup anchored at a window's click point
  lands there — and moves with it. The
  bridge does not touch `wlr_xdg_surface_from_wlr_surface` on a non-xdg parent (wlroots
  asserts there); pointer hit-testing finds the popup surface and `hb_layer_at` walks a popup
  back up to its layer. Where a popup goes is decided in `popups.blood`: it mirrors the
  positioner's anchor/gravity (xdg enum values, not bit flags) and then applies the client's
  `constraint_adjustment` bits in protocol order — **flip** (mirror the anchor/gravity on an
  overflowing axis; a flip that doesn't clear the overflow is reverted), **slide** (shift back
  inside the output, pinning an oversized popup to the left/top edge), **resize** (shrink the
  far edge, never below 1px). Without a constraint bit the raw positioner position is kept,
  even off-screen. The popup box is the usable area (output minus exclusive zones); when a
  bar appears or reserves space, or the parent view moves, every popup is re-placed and the
  client gets a new configure. Clients can also ask for a new spot at runtime with
  `xdg_popup.reposition` (`xdg_wm_base` is advertised as version 3): the compositor applies
  the new positioner, answers `repositioned` with the same token, then sends the new
  configure.
- **Dismissal**: a press inside an open popup reaches the client; a press outside dismisses
  it, and that dismissing click is not passed on to whatever is underneath (it closes the
  menu, it does not also press the button or focus the window there). If the client took an
  `xdg_popup.grab`, wlroots ends the grab and sends `popup_done`; the grab swallows the
  press. If the client did **not** take a grab (menus and tooltips that want to stay open
  while you interact elsewhere, or that forgot to grab), the compositor itself sends
  `popup_done` and swallows that one press. This works the same for popups on windows and
  popups on bars.
- **Closed**: `SUPER+Q` while a layer holds the keyboard sends that layer the protocol's
  `closed` event (it closes the launcher/menu, not the window underneath), and on quit every
  layer surface is sent `closed` before the display is flushed and torn down, so bars and
  launchers exit cleanly. `vlayer` destroys its surface and exits on `closed`.

Try it headless: `swaybg -c '#1d3557' &` for a wallpaper, then
`./tools/gen/vlayer bar &`, `./tools/gen/vlayer bottom &`, `./tools/gen/vlayer corner &`,
`./tools/gen/vlayer launcher &`, `./tools/gen/vlayer prompt &` or `./tools/gen/vlayer menu &`.
Click the left mouse button on the `menu` button to open its popup
(`./tools/gen/vpointer click none left 90 16`), click inside the popup for an item, click
outside to dismiss it, and press `SUPER+Q` while the menu or a launcher holds the keyboard to
send it `closed` (`wtype -M logo -k q -m logo`).

Popups can also belong to windows rather than bars: `./tools/gen/vwin menu &` opens a plain
window that fills the screen; a left click inside it opens a popup anchored at the click
point (`./tools/gen/vpointer click none left 300 300`), clicking an item inside logs it and
an outside click (on the bar, or on the window) dismisses the popup without clicking
through. `vwin flip` asks for `flip_x|flip_y|slide_x|slide_y`: clicking near the window's
bottom-right corner (`1100 650`) must flip the popup up and left, and dragging the window
with SUPER+left-drag makes the open popup follow and slide back on-screen. `vwin nograb`
opens the popup without a grab (an outside click on the window must still dismiss it), and
`vwin reposition` moves the popup to window-local (400,100) when you click an item in it.

Popup placements have their own presets: `./tools/gen/vlayer flip &` is a bottom-left bar
whose menu asks to `flip_y|slide_y` and must appear above the bar (click `90 704`);
`./tools/gen/vlayer slide &` is a full-width bottom bar with a right-edge button whose menu
asks to `slide_x|flip_y|slide_y` (click `1240 704`); `./tools/gen/vlayer reposition &` is a
top bar whose non-grabbing menu moves to x=600 when you click an item inside it; and
`./tools/gen/vlayer nograb &` is the top-bar menu without a grab, so an outside click must
still dismiss it.

## XWayland (X11 apps)

Hyprblood starts a lazy XWayland server (wlroots XWM) when the first X11 client
connects; the compositor log prints `xwayland ready on DISPLAY=:0`. Plain
(non-override-redirect) X11 windows are ordinary views: they go through the same Blood
layout, focus, workspaces, fullscreen, SUPER-drag and SUPER+Q close paths as xdg
toplevels, and receive their box through `wlr_xwayland_surface_configure`
(`ConfigureNotify`). Their keyboard focus is driven by `wlr_xwayland_surface_activate`
plus a normal keyboard enter on the X11 surface, so typing works like in any other
window. Override-redirect X11 windows (menus, tooltips, popups of X11 apps) are not
tiled or focused by Blood: each gets its own scene node placed at its X root
coordinates and raised above the window it belongs to, and pointer clicks reach it
through normal surface focus.

Limits of the XWayland support: there is no XWayland-specific focus model (e.g. rofi
style override-redirect windows that grab the keyboard are not handed keyboard focus),
override-redirect windows are not tied to a Blood workspace and do not follow a tiled
parent when it moves or hides, X11 clients cannot drag their own windows through
`_NET_WM_MOVERESIZE` (the request is wired to the same move/resize grabs as xdg
requests, but only the xdg side has been exercised live), and X11 popups are not managed
by the popup placement policy in `popups.blood` (they are separate override-redirect
windows positioned by Xwayland). A system without `/tmp/.X11-unix` makes Xwayland create
that directory itself (as root-owned `1777` would normally be) on first use.

## Project page

The project page lives at `site/` (static: `index.html`, `assets/` with the bundled JS,
CSS, fonts and the screenshots in `hyprblood/`). It is built from the Figma Make source
in `web/` — React 19, Vite 8 and Tailwind CSS v4 — and the built output is committed so
the page can be served as-is with no toolchain:

    python3 -m http.server -d site        # then open http://localhost:8000/

To change the page, edit `web/src/App.tsx` (content, links, keymap) or
`web/src/index.css` (theme) and rebuild:

    cd web && pnpm install && pnpm build
    rm -rf ../site && cp -r dist ../site

The build uses a relative base (`./`) so it works from any path, including the preview
panel and static hosting; publish directory is `site/`. Fonts (Inter, Space Grotesk,
IBM Plex Mono) are bundled in `web/src/fonts/`, so the page loads no external resources.
Site copy (title, description, favicon, Open Graph) is in `web/.figma/make/site.json`.

## Quick install

One command installs the dependencies, the Blood toolchain (when `blood` is not already on
`PATH`), builds the compositor and installs it with its `defaults/` look:

```sh
curl -fsSL https://raw.githubusercontent.com/code-smith404/Hyperblood/main/install.sh | sh
```

- Installs to `~/.local/opt/hyperblood` with a `~/.local/bin/hyprblood` symlink (`/usr/local`
  when run as root; `--prefix DIR` changes it). Run `hyprblood` from a TTY on real hardware.
- **wlroots 0.15:** Debian 12 ships it as `libwlroots-dev`, so the installer uses the system
  package. Arch, Fedora and other rolling distros ship newer wlroots (and Arch has no package
  called just `wlroots`), so the installer builds wlroots `0.15.1` from source into
  `~/.local/opt/hyperblood/wlroots` and `~/.local/bin/hyprblood` becomes a small wrapper that
  runs the compositor with `LD_LIBRARY_PATH` pointing at it. Blood links libraries by bare
  name (`-lwlroots`) and strips `CPATH` from the compiler's environment, so the installer
  leaves a compiler wrapper at `<prefix>/opt/hyperblood/wlroots/cc` and builds with
  `BLOOD_CC` set to it. wlroots is configured with `-Dxwayland=enabled` so a missing Xwayland
  or xcb header fails the configure step with a clear message instead of silently producing a
  wlroots without XWayland. This is the path the one-liner takes on Arch; it adds about a
  minute and needs `meson`, `ninja`, Xwayland and the wlroots build headers (listed below for
  manual builds). `--build-wlroots` forces it.
- Package managers: `apt-get` on Debian/Ubuntu (tested on Debian 12) and `pacman` on Arch
  (`clang gcc make wayland wayland-protocols libxkbcommon libdrm pixman lua54 pkgconf git curl
  tar meson ninja mesa libglvnd libinput seatd systemd-libs hwdata libxcb xcb-util-wm
  xcb-util-renderutil xcb-util-image xcb-util-keysyms libx11 xorg-xwayland`; Arch calls the
  libseat package `seatd`),
  plus `dnf` on Fedora (best-effort; Fedora's Lua is `lua-devel`, check that `lua5.4.pc` exists
  if the Blood link step fails). Only the Debian and bundled-wlroots paths were run when this
  was written; the Arch/Fedora package lists come from their package indexes, not a live run.
- Flags: `--prefix DIR`, `--ref REF` (branch or tag, default `main`), `--no-deps` (skip system
  packages), `--no-optional` (skip `swaybg`, `waybar`, `wofi`, `foot`), `--build-wlroots`.
  After `| sh` pass them as `| sh -s -- --no-deps`.
- `install.sh` is plain POSIX `sh` at the repository root — read it before piping. Running
  `./install.sh` inside a checkout builds that checkout instead of cloning.

## Build and run

Prefer to do it by hand? Dependencies (Debian/Ubuntu):

```sh
# any clang works; clang-16 is only the name the toolchain used to assume
sudo apt-get install -y clang libwayland-dev libxkbcommon-dev \
    wayland-protocols libdrm-dev libpixman-1-dev liblua5.4-dev meson ninja-build
# only Debian 12 / Ubuntu 22.04 still package a 0.15 wlroots; elsewhere the
# installer builds 0.15.1 for you and needs these too
sudo apt-get install -y libwlroots-dev
sudo apt-get install -y cmake xwayland libxcb1-dev libxcb-composite0-dev \
    libxcb-res0-dev libxcb-xfixes0-dev libxcb-dri3-dev libxcb-present-dev \
    libxcb-render-util0-dev libgbm-dev libegl-dev libgles-dev libudev-dev \
    libseat-dev libinput-dev libx11-dev libx11-xcb-dev libxcursor-dev
# optional, used by the default look: swaybg waybar wofi foot dbus-x11
# optional, for the captures and tests: grim wtype wayland-utils xwayland x11-apps x11-utils
```

Then, with the Blood toolchain on `PATH`:

```sh
export BLOOD_CC=clang
./proto/gen.sh          # once; needs wayland-scanner + wayland-protocols
blood test              # 43/43
blood check && blood lint
blood build             # produces ./hyprblood
```

`blood test` builds its own runner and does not inherit `LD_LIBRARY_PATH`, so when
wlroots was built into the bundle (`~/.local/opt/hyperblood/wlroots/lib`) register that
directory with the loader before running the suite:

```sh
echo "$HOME/.local/opt/hyperblood/wlroots/lib" | sudo tee /etc/ld.so.conf.d/hyperblood.conf
sudo ldconfig
```

Without it every case fails with `libwlroots.so.10: cannot open shared object file`, which
looks like 43 broken tests but is only the loader.

`blood-lint.json` allows `large_copy_struct` for the 80-byte `LayerSlot` table (32 fixed
slots, copied by value, which keeps the layer table code simple).

On Arch (and other distros with wlroots newer than 0.15) the packages are:

```sh
sudo pacman -S --needed clang gcc make wayland wayland-protocols libxkbcommon libdrm \
    pixman lua54 pkgconf git curl tar meson ninja mesa libglvnd libinput seatd \
    systemd-libs libxcb xcb-util-wm xcb-util-renderutil xcb-util-image xcb-util-keysyms \
    libx11 xorg-xwayland hwdata
# optional default-look tools: swaybg waybar wofi foot
```

Arch has no wlroots 0.15 package, so build 0.15.1 into a private prefix. Keep
`-Dxwayland=enabled`: with the default `auto` wlroots silently drops
XWayland support when `Xwayland` or an xcb header is missing, and the HyprBlood build then fails
on `wlr/xwayland.h`. Blood links libraries by bare name (no pkg-config) and strips `CPATH`
from the compiler's environment, so pass the bundled headers through a tiny compiler wrapper
(`BLOOD_CC`) and the loader path at run time:

```sh
sudo pacman -S --needed xwayland   # plus the packages above
curl -fsSL https://gitlab.freedesktop.org/wlroots/wlroots/-/archive/0.15.1/wlroots-0.15.1.tar.gz | tar xz
cd wlroots-0.15.1
meson setup build --prefix="$HOME/.local" --libdir=lib --buildtype=release \
    -Dexamples=false -Dwerror=false -Dxwayland=enabled
ninja -C build install
cd ..
mkdir -p "$HOME/.local/bin"
cat > "$HOME/.local/bin/wlroots-cc" <<'EOF'
#!/bin/sh
CPATH="$HOME/.local/include${CPATH:+:$CPATH}"
LIBRARY_PATH="$HOME/.local/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
export CPATH LIBRARY_PATH
exec clang "$@"
EOF
chmod +x "$HOME/.local/bin/wlroots-cc"
export BLOOD_CC="$HOME/.local/bin/wlroots-cc"
./proto/gen.sh && blood build
LD_LIBRARY_PATH="$HOME/.local/lib" ./hyprblood
```

On Debian/Ubuntu, `--build-wlroots` with the installer installs the extra build packages itself
(`xwayland`, `meson`, `ninja-build`, `libxcb-*-dev`, `libgbm-dev`, `libegl-dev`, `libgles-dev`,
`libudev-dev`, `libseat-dev`, `libinput-dev`, `libx11-dev`); without root, install those by
hand and pass `--no-deps`. When the installer builds wlroots itself it leaves the wrapper at
`~/.local/opt/hyperblood/wlroots/cc`, so a manual rebuild later is
`BLOOD_CC=~/.local/opt/hyperblood/wlroots/cc blood build` and the installed launcher sets
`LD_LIBRARY_PATH`.

### Try it in a window (nested on your current desktop)

You do not have to log out to try it. wlroots 0.15 has an X11 backend that opens the
compositor as an ordinary resizable window on your current session (start it from a terminal
inside your desktop). It needs XWayland — most Wayland desktops set `DISPLAY`; if
`echo $DISPLAY` is empty, start `Xwayland :1 &` and use `DISPLAY=:1`:

```sh
WLR_BACKENDS=x11 hyprblood
# or, from a checkout: WLR_BACKENDS=x11 ./hyprblood
```

- A 1024×768 window opens with the full default look (bar, wallpaper, tiled windows) and
  resizes with the window. `WLR_X11_OUTPUTS=1` is the default; `WLR_RENDERER=pixman` forces the
  software renderer if EGL/DRI3 misbehaves.
- Click the window to give it keyboard focus, then use the normal bindings (`SUPER+Return`,
  `SUPER+Q`, `SUPER+1..9`, …). Your host desktop keeps its own shortcuts, so some `SUPER`
  combinations may be taken by the host before HyperBlood sees them.
- This exercises layout, focus, workspaces, layer-shell (bar/wallpaper) and clients; it does
  not exercise DRM/KMS or libinput (real monitors, touchpad, lid), so use a TTY session on
  real hardware for those.
- The installer checks the wlroots `config.h` it built and warns if the X11 backend was left
  out (it needs the xcb/dri3/present/shm/xfixes headers listed above). `hyprblood` without
  `WLR_BACKENDS` still uses the real DRM + libinput backends.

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
(`./tools/build.sh` → `tools/gen/vpointer`, `tools/gen/vlayer` and `tools/gen/vwin`) and drive the
compositor with them:

```sh
./tools/gen/vpointer click none left 300 300              # plain click: focus the window under the cursor
./tools/gen/vpointer drag logo left 300 300 700 500       # SUPER + left drag: float + move
./tools/gen/vpointer drag logo right 800 400 1000 600     # SUPER + right drag: resize from nearest corner
./tools/gen/vpointer key logo 3                            # SUPER + 2: switch to workspace 2
```

`drag` holds SUPER (via `zwp_virtual_keyboard_v1`), presses the button at the start point,
moves in small steps and releases. `key` taps a raw evdev code — 2 is `1`, 3 is `2`, 16 is `Q` —
optionally with SUPER held, so every binding in the keymap table can be pressed from a script. The client has to send modifier state itself because
wlroots 0.15's virtual keyboard does not update xkb state from key events.

## What was verified

- Nested window mode (`WLR_BACKENDS=x11`) on Debian 12 under `Xvfb`: the installed bundle with
  its bundled wlroots 0.15.1 (XWayland + X11 backend enabled) opened a 1024×768 window showing
  the default bar, wallpaper and a tiled `foot` with the crimson focus border; `SUPER+D` opened
  the bundled wofi theme inside it, and a `grim` capture from the nested compositor matched the
  window content. Not verified: windowed mode on a real Wayland desktop's XWayland (no DRM, no
  host shortcut interaction here) or real hardware.

- `blood test` 43/43, `blood check` ok, `blood lint` 0 findings.
- Default look, headless 1280×720 with real `foot` clients: foot reports `using SSD decorations`
  (no client-side title bar), the focused window is outlined in `#dc2626` and unfocused ones in
  `#2f2f35`; focus changes, float/unfloat, fullscreen (border hidden) and closing all keep the
  frames correct, and the near-black backdrop `#0a0a0d` shows in the gaps without a wallpaper.
  fastfetch run inside foot reports `WM hyprblood (Wayland)`, `Terminal foot 1.13.1` and
  `Display 1280x720, 60 Hz`. Checked by inspecting the `grim` captures
  (`artifacts/default-desktop.png`, `artifacts/headless-3-terminals.png`,
  `artifacts/floating-terminal.png`, `artifacts/launcher.png`).
- Daily-driver additions verified live on a headless output with a config file: custom
  `bind = SUPER, T, spawn ...`, `SUPER+Shift+T`, `SUPER+S/Shift+S` swap, `SUPER+V` float/unfloat,
  `SUPER+Shift+2` move-to-workspace, `gaps = 14`, `kb_layout`/`kb_repeat`, two `exec-once`
  commands ran once (no zombie children left after they exited), a custom binding and
  `gaps = 24` took effect after `kill -HUP` (and `SIGUSR2`) with a deliberately bad config
  line reported and skipped, and the quit binding exits with status 0.
- Headless 1280x720 output, real `foot` clients: three terminals tiled master-left
  (10,10 750×700) with two stacked right (770,10 and 770,365, 500×345 each), see
  `artifacts/headless-3-terminals.png`.
- Killing the middle client unmaps/destroys it and the remaining two reflow to master
  750×700 + stack 500×700 (`artifacts/headless-2-terminals.png`).
- Keys injected with the `wlr-virtual-keyboard` protocol: `SUPER+J` cycles focus,
  `SUPER+2` switches to an empty workspace (`artifacts/headless-workspace-2-empty.png`
  shows only the backdrop), `SUPER+Return` spawns `foot` on that workspace and tiles it, `SUPER+Q` closes
  the focused window and the next one takes focus, `SUPER+Shift+Q` quits the display loop
  cleanly.
- `SUPER+F` toggles fullscreen live: the focused window covers the full 1280×720 output
  without decorations and toggling again restores the tiling.
- Pointer grabs via `tools/gen/vpointer`: a plain click forwards to the client; `SUPER+left
  drag` floats the master at +400,+200 and reflows the other window into the master tile;
  `SUPER+right drag` resizes the floating window from the nearest corner in 200 px steps
  down to 957×508 at (406,406) and the tiled window stays put on release.
- Layer shell live on headless, with `swaybg` and `tools/gen/vlayer`:
  - `swaybg -c '#1d3557'` maps on the background layer with exclusive zone -1: it fills the
    whole output and shows through the gaps and around the windows.
  - A top bar (top layer, top|left|right, exclusive 30, 1280×30) and a bottom bar
    (exclusive 40, 1280×40) shrink the usable area to y=30, h=650: both `foot` windows
    re-tile to (6,36) 757×638 and (769,36) 505×638, bottom edge at y=674, clear of the
    bottom bar at y=680.
  - A corner overlay (top|right, 120×80, margin 8, exclusive 0) lands at (1152,8) above the
    top bar and the stack window without reserving space.
  - Killing the bars logs `layer surface unmapped` / `destroyed` and the windows reflow
    straight back to (6,6) 757×708 and (769,6) 505×708 — verified by a follow-up `grim`.
  - An exclusive-keyboard launcher (overlay, centred 400×300) gets `keyboard enter` on map
    and receives the keys typed with `wtype`.
  - An on-demand prompt gets no keyboard on map; a plain click inside it gives it the
    keyboard and keys arrive; clicking a window underneath logs `keyboard leave` and the
    keyboard returns to the window. Killing a focused-keyboard layer also logs unmap and
    destroy and restores focus.
  - Layer-surface popups, with `vlayer menu`: clicking the 180×32 bar button opens an
    `xdg_popup` (200×140, created with `xdg_surface.get_popup(NULL, positioner)` and
    `zwlr_layer_surface_v1.get_popup`, with an `xdg_popup.grab`). The client logs
    `popup configure at 0,32 200x140` and `popup mapped 200x140`; `grim` shows the menu at
    (0,32)–(200,172), below the button and above the tiled terminals. Moving the pointer into it logs
    `pointer enter popup at 100,68` (screen 100,100 minus the popup origin) and a click
    there logs `button ... on popup` and `menu item clicked at 100,68`; keys typed with
    `wtype` reach the client while the popup is open. Clicking a window outside the popup
    logs `pointer leave popup` and `popup done` and the popup disappears; the layer stays.
  - Popup constraints, with `vlayer flip` (180×32 bottom-left bar, popup 200×140 anchored
    bottom-left/bottom-right asking `flip_y|slide_y`): the client logs `popup configure at
    0,-140 200x140`, and `grim` shows it at (0,548)–(200,688) above the bar. Clicking inside reaches the popup; starting
    `vlayer bottom` (a full-width 40px exclusive bar) shrinks the usable area and the
    compositor re-places the popup with `popup configure at 0,-148 200x140`. An outside
    click on a window ends the grab with `popup done`.
  - Popup sliding, with `vlayer slide` (1280×32 bottom bar, button at x 1200–1280, popup
    220×140 asking `slide_x|flip_y|slide_y`): `popup configure at 1060,-140 220x140`;
    `grim` shows it at (1060,548)–(1279,687), flush with the right edge above the bar.
    Inside clicks reach the popup; outside clicks send
    `popup done`.
  - Client-driven reposition and non-grab dismissal, with `vlayer reposition` (1280×32 top
    bar, popup opened with no `xdg_popup.grab`): `popup configure at 0,32 200x140`, and a
    click inside it makes the client send `xdg_popup.reposition` (token 0x2222). The
    compositor logs `popup repositioned`; the client logs `repositioned token=8738`
    **before** `popup configure at 600,32 200x140`, and `grim` shows the popup at
    (600,32)–(799,171). Clicking the bar outside the
    no-grab popup logs `dismissed popup on outside click` in the compositor and `popup
    done` in the client, and the client gets **no** button press for that click. `vlayer
    nograb` shows the same outside-click dismissal on the original top-bar menu preset.
  - Window-parented popups, with `vwin` (an xdg toplevel, 1268×678 at (6,36) next to the
    30px bar): `vwin menu` with a click at screen (1100,650) → window-local (1094,614) opens
    a popup whose parent is the window's `xdg_surface`; with no constraints it logs `popup
    configure at 1094,614 200x140` and `grim` shows it at (1100,650)–(1279,719), the raw
    position, partially off-screen. Hovering at (1150,680) logs `pointer enter popup at
    50,30`, the inside click logs `menu item clicked at 50,30`, and an outside click on the
    bar logs `popup done` (the grab ends; the bar receives no press).
  - `vwin flip` with a click at (1100,650) logs `popup configure at 895,475 200x140`;
    `grim` shows it at (901,511)–(1100,650), flipped up and left from the click point.
    Clicking inside logs `menu item clicked at 99,49`.
    Dragging the window 300px right with `vpointer drag logo left 300 300 600 300` moves the
    open popup with it: the compositor re-places it as the window moves (`popup configure
    at 887,475`, `849,475`, `812,475`, `774,475`) and `grim` shows the popup at
    (1080,511)–(1279,650) against the window's new left edge at x=306.
  - `vwin reposition` (no grab): click at (300,300) opens the popup at window-local
    (294,264); clicking the item logs `menu item clicked at 100,50`, `requested reposition
    token=13107`, `repositioned token=13107`, then `popup configure at 400,100 200x140`,
    and `grim` shows it at (406,136)–(605,275). An outside click on the bar logs
    `dismissed popup on outside click` and `popup done` with no press reaching the bar.
  - `vwin nograb`: with the popup open at (300,300), a click on the **parent window** at
    (900,500) logs `dismissed popup on outside click` and `popup done` in the client, and
    the window gets no button event for that click (the next click at (1000,600) opens a
    new popup there, confirming the press was consumed). Closing a window with `SUPER+Q`
    while its grabbed popup is open logs `close requested` in the client and unmaps and
    destroys the window cleanly in the compositor; a second `vwin` afterwards still gets its
    popup opened and placed at the right spot. Choosing an item in a `vwin` menu closes the
    popup from the client side while it still holds the grab (`menu closed by client`); the
    compositor cleans up the grab, and clicking the window again opens and places a new
    popup at the new click point. Typing (`wtype ok`) with a `vwin` popup open still reaches
    the window (the popup's grab belongs to the same client), and after the popup closes.
  - Fullscreen and workspaces with a view popup: after `SUPER+F` the window fills the output
    and a `vwin flip` click at (1100,650) opens the popup at (901,511)–(1100,650);
    `SUPER+2` hides the window and its popup together (`grim` shows only the wallpaper),
    `SUPER+1` brings both back, and clicking an item closes the popup from the client side.
  - Client-initiated interactive move and resize, with `vwin move` and `vwin resize`
    (the window calls `xdg_toplevel.move` / `xdg_toplevel.resize` with the press serial,
    as a client-side title bar or edge does): a plain left drag from (300,300) to (600,300)
    on `vwin move` logs `requested interactive move`, then `move grab started` / `move grab
    ended` in the compositor, and `grim` shows the window moved from x=6 to x=306 (it
    floats from then on). On `vwin resize`, a plain left drag from (1200,700) to (1000,600)
    logs `requested interactive resize (bottom-right)` and the client receives shrinking
    configures down to `configured 1068x608`; `grim` shows the window at (6,6)–(1073,613).
  - XWayland, with `xeyes`, `xmessage` and `xev` from `x11-apps` / `x11-utils` run as
    `DISPLAY=:0 xeyes` etc. against the headless compositor: the first client starts
    Xwayland lazily (`xwayland ready on DISPLAY=:0`, socket `/tmp/.X11-unix/X0` created by
    wlroots), and `xeyes` is mapped and tiled; `grim` shows its black/white stippled
    window filling exactly the tiled box (6,6)–(1273,713), with no wallpaper left inside
    it. A second client (`xmessage`) is tiled beside it, and `SUPER+Q` closes the focused
    X11 window (compositor: `asked the focused window to close`, then `window unmapped` /
    `window destroyed`; the process becomes a zombie). With `xev` focused, `wtype ok`
    makes `xev` log `KeyPress` for keysym `o` and `k`, and a virtual-pointer click logs
    `ButtonPress`, so keyboard and pointer input reach X11 clients. `SUPER`+left-drag on
    `xev` logs `move grab started` / `move grab ended` and the client receives
    `ConfigureNotify` at its new x (6 → 206, i.e. the window floated and followed the
    drag); `SUPER+F` logs `entered fullscreen` and the X11 window fills the output;
    `SUPER+2` hides it (wallpaper only) and `SUPER+1` brings it back. An override-redirect
    Xlib test window (240x140, mapped at root 400,250) renders at exactly
    (400,250)–(639,389) above the fullscreen window, and a click at (500,320) arrives in
    the client as `button pressed at 100,70`.
  - Client-requested maximize, with `vwin maximize` (a left click toggles
    `xdg_toplevel.set_maximized` / `unset_maximized`): the first click logs `requested
    maximize` and `client maximized a window`, the client is configured to 1280x690 (the
    usable area below the 30px bar) and `grim` shows it at (0,30)–(1279,719); the second
    click logs `requested unmaximize` and `client unmaximized a window`, the client is
    configured back to 1268x678 and `grim` shows it tiled again at (6,36)–(1273,713).
  - X11 client-requested maximize, with a small Xlib test client (`/tmp/vmax.c` in the
    test run, not committed) that sends a `_NET_WM_STATE` client message (add/remove
    `_NET_WM_STATE_MAXIMIZED_VERT` + `_NET_WM_STATE_MAXIMIZED_HORZ`) on a left click, like
    a titlebar maximize button. With the 30px bar and the window tiled at (6,36)–(1273,713),
    the first click logs `requested maximize`, the compositor logs `client maximized a
    window`, the client is configured to 1280x690 at (0,30) and `grim` shows it at
    (0,30)–(1279,719); `xprop` on the X window
    while maximized reports `_NET_WM_STATE(ATOM) = _NET_WM_STATE_MAXIMIZED_VERT,
    _NET_WM_STATE_MAXIMIZED_HORZ, _NET_WM_STATE_FOCUSED`. The second click logs `requested
    unmaximize` and `client unmaximized a window`, the client is configured back to
    1268x678 at (6,36), and `grim` shows it tiled again at (6,36)–(1273,713). `SUPER+Q`
    then closes it (`close requested`, unmapped, destroyed) with the compositor still alive.
  - Regression after the XWayland change (xdg path): `vwin flip` popup still flips to
    (895,505)–(1094,644), an item click closes it from the client side, and a SUPER-drag
    still moves the window from x=6 to x=306; `blood test` 33/33, `blood lint` clean.
  - Regression after the popup changes: `vlayer menu` with a grab still opens at 0,32,
    takes an inside click, and closes on an outside click; `SUPER+Q` with a layer keyboard
    still logs `closed by compositor`; `SUPER+Shift+Q` still sends `closed` to all layers
    and exits cleanly with no errors in the compositor log.
  - `SUPER+Q` while the menu layer holds the keyboard logs `asked layer surface to close`
    in the compositor and `closed by compositor` in the client, which destroys its surface
    and exits (compositor logs unmap/destroy); both terminals stay open and the tiling
    returns to full height. `SUPER+Shift+Q` sends `closed` to every layer (bar, corner and
    menu all logged `closed by compositor`) and the compositor exits.

## Not done yet (honest limits)

- Popups: the compositor tracks up to 32 popups at once; repositioning moves the popup
  visually at once and waits for the client's next configure to commit the final size (it
  does not delay the move until the configure is acknowledged). A popup whose parent surface
  is not tracked by the compositor stays at the output origin. Nested popup chains are
  placed relative to the top-level parent's origin only. The popup box is always the
  single output's usable area.
- Layer shell is deliberately minimal beyond the placement policy: there is no session-lock
  or `set_layer`-specific handling (a changed layer is reparented on commit), and layer
  surfaces are placed on the single output only. `xdg_wm_base` is advertised as version 3
  just so `xdg_popup.reposition` is available to clients; nothing newer is implemented.
- XWayland: see the limits listed in the XWayland section (no keyboard-grabbing
  override-redirect focus like rofi, override-redirect windows not tied to workspaces,
  `_NET_WM_MOVERESIZE` not exercised live, X11 popups not managed by the Blood popup
  policy, drag-and-drop / clipboard between X11 and Wayland not checked).
- Maximize: a client-maximized view fills the usable area (below bars, like tiling) and
  stays out of the tiling; it is not a separate "maximized" state on top of fullscreen, a
  maximized view is not restored to a pre-maximize size when the output resizes, and an
  X11 maximize request only counts when both maximize atoms are set (half-vertical or
  half-horizontal maximize through `_NET_WM_STATE` is treated as not maximized).
- Everything that makes Hyprland Hyprland beyond tiling is still open: animations,
  per-window rules, multiple outputs, touchpad/libinput settings, idle/session-lock.
- The C bridge hard-codes a single output origin (0,0); key repeat, xkb layout/variant/options
  and bindings/gaps come from the config file.
- Config limits: 64 bindings, 8 `exec-once` commands, 96-byte command strings, 32-byte
  layout/variant, 96-byte options; a keyboard binding needs at least one of SUPER/SHIFT/CTRL/ALT
  (modifier-less keys are never grabbed); `spawn` runs through `/bin/sh -c`; there are no
  per-device settings and errors are only logged as a count ("config had bad lines"), not with
  line numbers.
