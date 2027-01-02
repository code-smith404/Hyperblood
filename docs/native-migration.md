# Native Blood migration

The goal is a HyperBlood whose compositor, protocol server, window management and
desktop components are written in Blood, with wlroots, the C bridge and Lua gone.

This file is the record of what exists, what was measured, what is next, and what
is genuinely blocked. It is updated as phases land; it does not describe work that
has not been compiled and tested.

## Status

| Phase | State |
| --- | --- |
| 1. Dependency inventory | done (this document) |
| 2. Native architecture | done (this document) |
| 3. Wire codec + object table | done, 87 tests in `native/` |
| 4. Transport + event loop | done: unix socket, `recvmsg`/`sendmsg` with `SCM_RIGHTS`, framing, object model, request dispatch, poll-driven multi-client loop. |
| 5. Core protocols | done: `wl_display`, `wl_registry`, `wl_compositor`, `wl_surface` (create/destroy/attach/damage/frame/commit), `wl_shm` (format events, pool mmap/resize/destroy, buffer create/destroy/release), `wl_callback.done`, `wl_output` info, `wl_seat` capabilities/name, `xdg_wm_base` + `xdg_surface`/`xdg_toplevel`/`xdg_popup`/`xdg_positioner`, `zwlr_layer_shell_v1` + `zwlr_layer_surface_v1` |
| 6. Backend: DRM/KMS, GBM/EGL renderer, damage, frame callbacks | headless software output + frame callbacks done; software KMS backend implemented (`native/drm.blood`): an optional seventh argument names a card node, the server probes resources/connector/encoder via `ioctl` with byte-built kernel structs, picks the preferred or largest mode, allocates/maps a dumb XRGB8888 buffer, sets CRTC and presents every commit with a page flip. The ioctl numbers and record parsing are unit-tested against libdrm's ABI (8 tests) and a missing/failed card falls back to the headless output (verified here). Not verified on hardware (no `/dev/dri`); GBM/EGL GPU rendering and damage tracking are not implemented |
| 7. Input: evdev, keymaps, seat, pointer/keyboard routing | event decoding, key/button state, modifiers and pointer motion done as pure logic (7 tests); the seat advertises pointer and keyboard, `get_pointer`/`get_keyboard` create the child objects, and focusing a committed surface sends `wl_pointer.enter` at the pointer position plus `wl_keyboard.enter` and `modifiers`. `get_keyboard` now sends `wl_keyboard.keymap` (format `xkb_v1`, the us pc105 keymap text in a memfd passed by `SCM_RIGHTS`); focus is managed at the server with `wl_pointer.enter`/`leave` and `wl_keyboard.enter`/`leave`/`modifiers` (opcode 4), surface-local pointer coordinates, fallback to the last mapped toplevel, and one tiling strip shared by all clients in acceptance order. Device loop done: an optional sixth argument names an event device node (or a FIFO carrying `struct input_event` records); the server opens it, watches it in the poll loop, reassembles partial 24-byte records and routes each event to the focused client: `wl_pointer.motion` at surface-local 24.8 fixed coordinates, `wl_pointer.button`, `wl_pointer.axis` for wheel steps, each followed by `wl_pointer.frame`, plus `wl_keyboard.key` (evdev code + 8) for press, repeat and release and `wl_keyboard.modifiers` when the depressed/locked mask changes (Caps Lock included). Verified end to end through a FIFO in `protocol_smoke.py`. Automatic `/dev/input/event*` discovery, libinput/libudev/libseat device acquisition, pointer-follows-focus warping and a real hardware run are still missing (no `/dev/input` here) |
| 8. Desktop components: bar, launcher, notifications, screenshots | bar, launcher, notifications and screenshot regions drawn into the output and pixel-checked (`native/font.blood`, `native/desktop.blood`); interaction lives in `native/session.blood`: Super toggles the launcher, Super+1..9 switches workspace, typing filters, arrows move the selection, Enter activates, and clicks hit-test the pills and rows. The device loop of phase 7 feeds it from a live device node or FIFO, and a replayed evdev script at startup scripts it deterministically for the pixel tests |
| 9. Remove wlroots, Lua and `bridge.c` | Lua 5.4 removed: bridge Lua pass, `hb_lua_config`/`hb_str_free`, Blood Lua config path, build/install link and `defaults/config.lua` (now plain `defaults/config`). Native config support landed: `native/config.blood` parses the same config syntax with evdev key codes; the server reads an optional eighth argument or `HYPRBLOOD_CONFIG` (built-in keymap as fallback), applies `gaps`, runs `exec-once` commands through `native/spawn.blood` (fork/execve via `/bin/sh`, children reaped with `waitpid`), and dispatches `bind = mods, key, action` for spawn, close, quit, focus/swap next/prev, fullscreen, float, workspace/movetoworkspace and reload. Toplevels track workspace, rank, floating and fullscreen state. A pure-Blood Lua subset (`native/luaconf.blood`) parses legacy `config.lua` scripts with no liblua: comments, strings, concat, locals, numeric for loops, tostring, os.getenv, table literals, bind (3/4 args or one line), exec_once and globals; `.lua` paths or sniffed Lua content are compiled to plain lines for the same parser. The configured xkb layout/variant/options build the keymap sent to keyboards (`native/keymap.blood` `build`), reload resends it to existing keyboards, and `kb_repeat` is applied to an evdev device with EVIOCSREP. wlroots and `bridge.c` stay until the native server reaches parity with the legacy session (see the gap list under Blockers): XWayland, multi-output, window rules, and the wider protocol surface real clients expect (data device, decorations, etc.) |
| 10. Benchmarks and tuning | headless memory/idle-CPU/commit benchmark done (`native/test/benchmark.py`); tuning done on the software path: release `--opt 3` build plus blitting straight from the mapped shm pool (no per-frame heap copy; each visible row converted into a reused line buffer and bulk-copied) took full-frame commits from 127/s (7.9 ms) to 295/s (3.4 ms) and one client's peak VmRSS from 11.4 to 7.7 MiB. Hardware paths (KMS page-flip latency, GPU) remain unmeasured |

The current `main` branch still builds the wlroots compositor; the native core
grows beside it in `native/` until it can replace a subsystem, so the project
stays buildable the whole way. Lua 5.4 is already gone from that build (phase 9,
first part): the compositor, bridge, build manifest, installer and defaults no
longer reference it, and the plain Blood parser in `config.blood` is the only
config reader. `config.lua` is no longer read. wlroots and `bridge.c` remain
until the native backend and input loop can take over, which the next two
blockers defer.

## Measured baseline

Current compositor, this sandbox, headless backend, pixman renderer, no clients,
1280x720 outputs, read from `/proc/<pid>/status` and `smaps_rollup`:

| Scenario | VmRSS | PSS | private anonymous | shm framebuffers |
| --- | --- | --- | --- | --- |
| 1 output | 11.8 MiB | 10.0 MiB | 1.6 MiB | 3.5 MiB |
| 3 outputs | 29.5 MiB | 27.6 MiB | 12.2 MiB | 10.5 MiB |

Idle CPU with one output: 0.2% of one core (2 ticks per 10 s).

Reading of those numbers: HyperBlood's own heap is 1.6 MiB; the rest is shared
libraries (6.8 MiB of mapped code, `libglib`, `libsystemd`, `libinput` and
`libwlroots` included) plus one 3.7 MB pixman shadow buffer per output. Each extra
output costs about 9 MiB, roughly a third of it framebuffer.

These are the numbers the native stack has to beat, and the reason libinput,
glib and systemd show up in the first place: they arrive as transitive
dependencies of wlroots.

## Inventory

Measured on `main` at `872e94f`.

Blood, 3,652 lines over 7 modules:

| Module | Lines | Role |
| --- | --- | --- |
| `compositor.blood` | 1,633 | session, outputs, views, protocol wiring through FFI |
| `tests.blood` | 712 | 44 policy tests |
| `config.blood` | 641 | config parsing and key binding table |
| `popups.blood` | 291 | xdg popup placement policy |
| `layers.blood` | 189 | layer-shell exclusive zones and anchors |
| `main.blood` | 117 | entry point |
| `layout.blood` | 52 | master-stack tiling geometry |

C, 3,349 lines: `bridge.c` (2,049) plus `tools/vlayer.c` (562),
`tools/vwin.c` (514) and `tools/vpointer.c` (224).

Protocol headers: 21 generated `*-protocol.h` files in `proto/`, produced by
`proto/gen.sh` from the XML files checked in beside them.

Runtime libraries of the shipped binary (30, from `ldd`): the compositor-relevant
ones are `libwlroots.so.10`, `libwayland-server.so.0`, `libwayland-client.so.0`,
`libinput.so.10`, `liblua5.4.so.0`, `libxkbcommon`, `libdrm.so.2`, `libgbm.so.1`,
`libEGL.so.1`, `libGLESv2.so.2`, `libpixman-1.so.0`, `libseat.so.1`,
`libudev.so.1`, `libsystemd.so.0`, `libglib-2.0.so.0`, `libgobject-2.0.so.0`,
`libwacom.so.9`, `libmtdev.so.1`, `libevdev.so.2`, `libgudev-1.0.so.0`.

## Dependency classification

| Dependency | Category | Decision |
| --- | --- | --- |
| wlroots | forbidden | replaced by native scene, output, seat and backend modules |
| libwayland-server | forbidden | replaced by `native/wire.blood` plus generated Blood protocol code; it is the implementation, not an interface |
| libinput | replaceable | replaced by evdev + `libudev` device discovery |
| Lua 5.4 | removed | removed in phase 9: the bridge Lua pass, build link, installer packages and `hb_lua_config` are gone; config is plain `key = value` parsed by `config.blood` |
| `bridge.c` and `tools/*.c` | forbidden | replaced by Blood modules; deleted with wlroots |
| libdrm, libgbm, libEGL, libGLESv2 | system interface | kept: kernel DRM ioctls and Mesa's driver interface |
| libxkbcommon | system interface | kept: compiles XKB keymaps from the system data files |
| libseat, libudev, libsystemd | system interface | kept: session, device and logind integration |
| pixman | system interface | kept as the software renderer |
| wayland-protocol XML | data | used as the source for generated Blood bindings |
| XWayland | external application | documented integration, not part of the Blood implementation |
| terminals, browsers, editors | external application | unchanged clients |

`libxkbcommon` is the one judgement call worth stating plainly: implementing XKB
compilation in Blood would mean reimplementing a specification with no compositor
semantics in it. It is treated as a system data-format library, the same way a
font stack is.

## Native architecture

Layers, bottom up. Only the first two exist today.

```
+-------------------------------------------------------------+
| desktop components: bar, launcher, notifications, screenshot |
+-------------------------------------------------------------+
| window management: layout, focus, workspaces, rules          |
+-------------------------------------------------------------+
| protocols: xdg_shell, layer_shell, shm, seat, output, decor   |
+-------------------------------------------------------------+
| object model: registry, globals, resources, events            |
+-------------------------------------------------------------+
| transport: unix socket, SCM_RIGHTS, epoll loop, buffers       |
+-------------------------------------------------------------+
| wire codec: headers, argument encoding        [native/wire]   |
+-------------------------------------------------------------+
| backend: DRM/KMS + GBM/EGL, or headless + pixman              |
+-------------------------------------------------------------+
```

Rules the native code follows:

- One module per subsystem, no cycles, pure logic separated from syscalls so it
  can be tested headlessly.
- FFI is allowed only for kernel and driver interfaces (DRM ioctls, EGL/GBM,
  epoll, `SCM_RIGHTS`) and for `libxkbcommon`. Every FFI symbol is declared in one
  place and documented at the declaration.
- No compositor behaviour lives behind FFI. If a decision needs wlroots state
  today, it becomes a Blood struct owned by a Blood module.
- Fixed-capacity tables for per-client state; allocation only when a client
  creates something.

Implemented so far:

- `native/wire.blood`: 8-byte little-endian message header, u16/u32 encoding and
  decoding, string arguments with length prefix and NUL padding, 24.8 fixed point,
  and a decoder that rejects short, misaligned or over-long messages instead of
  reading past the buffer.
- `native/object.blood`: the per-client object table, bounded at 256 entries, with
  duplicate-id refusal, release and live counting.
- `native/transport.blood`: the socket transport. One anonymous 16 KiB mapping per
  server holds the cmsg control block, the iovec and an 8 KiB data area, giving
  `recvmsg`/`sendmsg` a stable address with no C helper. The `cmsghdr` layout for
  `SCM_RIGHTS` is written by hand; descriptors are queued per client and consumed
  by the request that names them. Received descriptors are closed when the client
  is dropped, so an fd flood or truncation loses the client, not the server.
- `native/display.blood`: the server itself. A unix socket, one object table per
  client, a `std.sys.Poll` readiness loop serving up to 16 clients at once,
  incremental framing across reads, and dispatch for `wl_display.get_registry`,
  `wl_registry.bind`, `wl_compositor.create_surface`,
  `wl_surface.attach`/`damage`/`frame`/`commit`/`destroy`, `wl_callback.destroy`,
  `wl_display.sync`, `wl_shm.create_pool` (pops the passed descriptor and maps it
  read-only), `wl_shm_pool.create_buffer`/`resize`/`destroy`,
  `wl_buffer.destroy`, `wl_output` geometry/mode/scale/done on bind, `wl_seat`
  capabilities (pointer + keyboard) and name on bind, `xdg_wm_base` (destroy,
  create_positioner, get_xdg_surface, pong), `xdg_surface` (destroy,
  get_toplevel, get_popup, set_window_geometry, ack_configure), `xdg_toplevel`
  (destroy; parent/title/app-id/move/resize/size-hints/maximize/fullscreen/
  minimize accepted without policy), `xdg_popup` (destroy, grab, reposition),
  `zwlr_layer_shell_v1` (get_layer_surface, destroy) and
  `zwlr_layer_surface_v1` (size, anchor, exclusive zone, margins, keyboard
  interactivity, popup, ack_configure, destroy, layer). It advertises
  `wl_compositor` 4, `wl_shm` 1, `wl_seat` 7, `wl_output` 3, `xdg_wm_base` 6 and
  `zwlr_layer_shell_v1` 4, sends `wl_shm.format` (ARGB8888, XRGB8888) on bind,
  validates buffer bounds, format and pool lifetime, and drops a client that
  names a destroyed object or sends a malformed request. Pools keep their mapping
  alive while buffers created from them exist, even after the pool object is
  destroyed. Toplevels are re-tiled and re-configured (`xdg_toplevel.configure` +
  `xdg_surface.configure` with a new serial) when another toplevel is created or
  destroyed, and when a mapped layer surface changes its exclusive zone or is
  destroyed; the built-in bar counts as a 32-pixel top reservation.
- `native/shell.blood`: placement policy as pure geometry. Toplevels tile the
  usable area in equal columns (the last column takes the rounding remainder);
  each toplevel is configured with its column size and tiled states
  (tiled_left/right/top/bottom) and re-configured whenever the window set
  changes, a layer reserves or releases space, or the bar appears. Mapped layer
  surfaces with a positive exclusive zone reserve that many pixels along the
  anchored edge (top, else bottom, else left, else right); reservations merge to
  the largest per edge and the usable area clamps at zero. Layer surfaces follow
  wlr-layer-shell anchoring: anchors on both sides fill between margins, one side
  pins to that edge, neither centers, and top/left/right/top+left/right
  combinations are honoured. Not yet done: there are no floating, focus or popup
  placement rules. Toplevels of all clients share one tiling strip ordered by
  client acceptance sequence and creation order; re-tile and focus run in
  `settle` after each client request batch.
- `native/render.blood`: the software compositing path, pure functions over byte
  buffers: clear a 1280x720 RGB canvas to the backdrop (#0a0a0d), blit an
  ARGB8888/XRGB8888 shm buffer at an integer offset with edge clipping, and
  encode a binary PPM snapshot. Committing a surface with a buffer blits its
  pixels, sends `wl_buffer.release` for that buffer and `wl_callback.done` for
  every frame callback waiting on the surface. Optional second argument
  `hyperblood-native <socket> [snapshot.ppm]` rewrites the PPM on each commit, so
  the composited pixels can be checked without a GPU or a display.

- `native/input.blood`: the input state machine, pure logic over decoded evdev
  records. It decodes the 24-byte little-endian `struct input_event` (timeval,
  type, code, value) and rejects partial records, classifies key values as
  press, repeat, release or ignored, remembers which keys are down, computes
  the depressed modifier mask (Shift, Control, Mod1/Alt, Mod4/Super) and the
  Caps Lock locked toggle (press only, never repeat), translates evdev key
  codes to xkb codes (+8), maps mouse buttons to wl_pointer button numbers,
  clamps relative pointer motion to the output and converts wheel steps to
  Wayland 24.8 fixed point. The functions stay module-private until the device
  loop in `display.blood` calls them.

- `native/keymap.blood`: the us pc105 keymap in RMLVO include form, written
  into a memfd for `wl_keyboard.keymap`; clients resolve the includes from
  xkb-data, so the server needs no xkbcommon binding.

- `native/font.blood`: a 5x7 bitmap font (digits, uppercase letters, a few
  punctuation marks; lowercase folds to uppercase) with `text_width`,
  `fit_chars` and `draw_text` into the RGB canvas. It replaces libfreetype,
  pango and cairo for the built-in components.
- `native/desktop.blood`: the desktop components as pure functions over the
  canvas. The bar is a 32px strip with five workspace pills (the active one
  lit and numbered from 1), the active window title clipped to the room left
  before a right-aligned `HH:MM:SS` clock. The launcher is a centred panel,
  filtered case-insensitively by query, capped at eight rows, with the
  selected row highlighted. Notifications stack top-right below the bar, each
  with an accent stripe, title and body. `crop` produces a clipped screenshot
  region, padding anything outside the output with the backdrop.

`display.blood` wires the components in behind an optional third argument:
`hyperblood-native <socket> [snapshot.ppm] [bar,launcher,notices|all]
[x,y,w,h] [input-script] [input-device]`. With `bar` enabled, toplevels tile the area below the bar
(1280x688 instead of 1280x720) and the bar shows the title of the first mapped
toplevel (`xdg_toplevel.set_title` is now stored, up to 40 bytes). The
launcher lists those titles, and a notification titled with the window name
appears when a toplevel maps and expires after 24 commits. The optional
fourth argument writes `x,y,w,h` as the snapshot (a screenshot of that region)
instead of the full frame. Without the desktop argument the server behaves
exactly as before.

The output exists only in software: there is no DRM/KMS device or GBM/EGL renderer
yet (see the blockers below). Input can come from a replayed script at startup or
live from the device node or FIFO named by the sixth argument. A client can walk the registry,
create a surface, attach a shm buffer, commit and see its pixels in the
snapshot, but nothing is presented on real hardware.

Phase 9 removal, first part (Lua 5.4): `bridge.c` no longer includes or calls
Lua (`hb_lua_config`, `hb_str_free` and the `config.lua` conversion pass are
deleted), `package.blood` links `wlroots wayland-server xkbcommon dl` only,
`main.blood` drops the `lua_config`/`str_free` externs, `compositor.blood`
resolves `$HYPRBLOOD_CONFIG` or `<config dir>/config` and nothing else,
`defaults/config.lua` became the plain `defaults/config`, and `install.sh` plus
the README no longer install or mention a Lua package. Verified in this sandbox
by rebuilding the legacy compositor (`blood build`), running its 44 tests, 0
lint findings, and confirming `ldd hyprblood` has no `liblua` entry. wlroots,
`libwayland-server` and `bridge.c` are still linked; the rest of phase 9 stays
gated on phases 6-7.

Native config support (phase 9, second part): `native/config.blood` mirrors the
legacy `config.blood` semantics -- `gaps`, `kb_repeat`, `kb_layout`, `exec-once`
and `bind = MODIFIERS, KEY, ACTION` -- but matches keys by evdev code instead of
keysym. Parsing starts from empty binds and execs with default gaps (10), repeat
(25/600), unknown or malformed lines are counted and skipped, duplicate binds
replace in place and `exec-once` keeps up to eight entries. The server takes the
config path as an optional eighth argument or from `HYPRBLOOD_CONFIG`, falling
back to the built-in keymap; an unreadable path also falls back. `exec-once`
runs once at startup, and bindings drive spawn, close, quit, focus/swap
next/prev, fullscreen, float, workspace 1..9, movetoworkspace and reload. A
binding on a non-modifier key press keeps held modifiers current, swallows the
matching release and runs the action; reload re-reads the same path and
re-tiles. `native/spawn.blood` builds `/bin/sh -c <cmd>` and the inherited
environment in one anonymous scratch mapping, forks, execs in the child only,
and the event loop reaps exited children with `waitpid(WNOHANG)` through a small
scratch status mapping. Toplevels gained workspace, rank, floating and
fullscreen flags: tiled windows on the active workspace share one rank-ordered
strip inset by the configured gaps, floating windows keep a centred 60% box,
fullscreen windows cover the output, and windows on other workspaces are hidden
while their buffers are still released. The protocol smoke suite passes a
zero-gap config to the earlier scenarios to keep exact geometry, and a new
config scenario checks `exec-once` markers, gap geometry, a spawn binding, a
close binding receiving `xdg_toplevel.close`, and quit stopping the server.
A Lua scenario starts the server with a `hyperblood.lua` that uses `--`
comments, `local`, `os.getenv`, a `for` loop, `tostring`, `..` concatenation
and table syntax: it checks `exec-once` with the environment value, the
compiled keymap text on `wl_keyboard.keymap` (`pc+de(nodeadkeys)+inet(evdev)`
with converted options), a reload after editing the file to `fr` resending the
keymap to the existing keyboard, the gap geometry, a spawn binding built by
concatenation, and quit.

Tests: 87 Blood unit tests (including a live `SCM_RIGHTS` descriptor round-trip
over a socket pair, the software renderer's blit/clip/PPM rules, the exclusive
zone/tiling/column and layer placement geometry, evdev record decoding, key/modifier state, button
mapping and pointer motion, font glyph rows and text fitting, and the bar,
launcher, notification and screenshot-crop pixels), plus
`native/test/protocol_smoke.py`, a client written against the wire protocol
itself. It connects, walks the registry, binds `wl_compositor`, creates and
commits a surface, round-trips a sync, destroys the surface, passes a
shared-memory descriptor, creates/resizes/destroys a pool and a buffer, runs
two clients concurrently, checks that protocol errors (destroyed object,
fd-less pool, oversized buffer) drop only the offending client, and commits a
2x2 coloured buffer with a frame callback: it requires `wl_shm.format` events on
bind, `wl_buffer.release`, `wl_callback.done`, the exact composited pixels in
the PPM snapshot (including a clipped attach), and the backdrop everywhere else.
A shell client checks `wl_output` geometry/mode/scale/done, `wl_seat`
capabilities/name, the full xdg_surface configure/ack_configure handshake for
two toplevels (1280x720 then 640x720 in the second column), title/app-id and
toplevel pixels in their columns, and a top-anchored 1280x32 layer-shell bar
with its configure/ack, release and pixels. A desktop client starts a second
server with `all` and checks the bar strip, workspace pills, title and clock
pixels, the toplevel tiled below the bar, the launcher panel, the notification
and its expiry state; a screenshot client checks that a `100,40,320,180`
region snapshot is exactly that size and that a region crossing the output
edge is padded with the backdrop. A device client starts the server with a
FIFO as its sixth argument, maps a surface, waits for pointer and keyboard
focus, then writes `input_event` records: relative motion, button press and
release, `KEY_A` press/repeat/release, Shift press/release, Caps Lock and a
wheel step. It requires the focused client to receive the matching
`wl_pointer.motion`/`button`/`axis`/`frame` and `wl_keyboard.key`/`modifiers`
events, with xkb keycodes, depressed/locked masks and fixed-point axis values.
A config client starts the server with a config file: it checks `exec-once`
marker files at startup, the gapped configure size (gaps = 20 on 1280x720 gives
1240x680), a `spawn` binding creating its marker, a `close` binding delivering
`xdg_toplevel.close` (opcode 1) to the focused window, and a `quit` binding
ending the process.

## Native benchmark (phase 10)

`native/test/benchmark.py` drives the built server over its socket with no
DRM node, GPU or input device involved: it samples `/proc/<pid>/status`,
`smaps_rollup` and `/proc/<pid>/stat`, then commits full 1280x720 ARGB8888
frames from one `wl_shm` client. The server is built the way `test/run.sh`
builds it, `blood build --release --opt 3`. Measured in this sandbox:

| Scenario | VmRSS | PSS | anonymous | idle CPU |
| --- | --- | --- | --- | --- |
| native server, no clients | 4.3 MiB | 3.2 MiB | 2.7 MiB | 0.00% (0 ticks in 3 s) |
| one 1280x720 shm client, 200 full-frame commits | 6.3 MiB (peak 7.7) | 3.2 MiB | 2.8 MiB | - |

Commit throughput: 295 full-frame commits per second (3.4 ms each), measured
from the client's last commit to the `wl_display.sync` reply. The server no
longer copies the client's pixels into its own heap: the blit reads straight
from the pool's read-only mapping, and each visible row is converted into a
reused RGB line buffer and copied over the canvas in one bulk copy. Before
those two changes the same benchmark measured 127 commits per second (7.9 ms),
11.4 MiB VmRSS for the client scenario and 6.3 MiB anonymous, because every
attach copied the 3.5 MiB frame byte-by-byte into a fresh Vec. The idle
footprint is unchanged; the throughput more than doubles and the server's
private anonymous set with an attached client drops to 2.8 MiB.

Against the wlroots baseline (11.8 MiB VmRSS / 10.0 MiB PSS / 1.6 MiB private
anonymous / 0.2% idle CPU with one output and no clients): the native server
idles at about a third of the baseline's memory and below its CPU floor, and
carries no libwlroots, libinput, glib or systemd mappings at all. It replaces
no part of the shipped compositor yet, so this is a floor, not a win. The
remaining software cost is the per-pixel channel swizzle in the blit (the
canvas is packed RGB for the PPM snapshot and desktop widgets); hardware KMS
output, damage tracking and GBM/EGL would cut the work actually done per
frame and cannot be measured here.

## Blockers and exceptions

- **No DRM device or GPU in this container.** The KMS backend, atomic modesetting
  and EGL rendering cannot be verified here. They need hardware or a CI runner
  with a DRM node; the headless backend can be exercised anywhere.
- **wlroots and `bridge.c` are not removed yet.** Phase 6-7 blocks are mostly
  lifted (software KMS backend and a watched evdev loop exist), but the native
  server is not yet a drop-in replacement for a real session. Concrete gaps
  before `bridge.c` and wlroots can be deleted:
  - XWayland: the legacy compositor starts it and manages X11 windows; the
    native server has no XWayland integration at all.
  - Input: xkb layout/variant/options build the keymap (`pc+layout(variant)+inet(evdev)+option(value)`) and reload resends it to existing keyboards; `kb_repeat` is applied to the opened evdev device with EVIOCSREP (a FIFO rejects it harmlessly). Pointer focus-follows-motion and the cursor-image protocol are not implemented.
  - Outputs and windows: only one output exists; workspaces, floating and
    fullscreen windows are in the native shell, but window rules, maximising
    on demand and interactive move/resize are not.
  - Protocols real clients expect beyond the ones listed in phase 5 (for
    example wl_data_device, xdg-decoration, text-input, presentation) are not
    served yet, so common apps would not run correctly on it.
  When `libwlroots-dev` is installed (it is available on Debian 12 and was
  installed in this sandbox), the legacy build and its 44 tests run here; only
  the hardware paths remain unverifiable.
- **No `/dev/input` or seat device in this container.** The device loop itself
  is implemented and proven over a FIFO, but it reads the one node named on the
  command line: automatic discovery of `/dev/input/event*`, libinput/libudev/
  libseat device acquisition and a real hardware device cannot be exercised
  here. The decoding and state logic in `native/input.blood` is unit-tested
  against synthetic records, and the FIFO test proves the routing path.
- **The desktop layer is driven by a replayed evdev stream or a FIFO, not real
  hardware.** Launcher opening, workspace switching and pointer motion come
  from a recorded input script replayed at startup or from the watched device
  node, notifications come from toplevel mapping rather than a notification
  bus, and the screenshot region is a command-line argument rather than an
  interactive selection. Config bindings now drive the window actions (spawn,
  close, quit, focus/swap, fullscreen, float, workspace, reload); pointer-
  follows-focus warping is not implemented yet.
- **XWayland** stays an external integration. It is an X server, not part of the
  compositor.
- **`libxkbcommon`** stays, for the reason given above.

## Building and testing the native core

```sh
export PATH="$HOME/bin:$HOME/.blood/bin:$PATH"   # clang 16 wrapper + blood
cd native
sh test/run.sh          # check, 87 unit tests, lint, build, then the socket client
python3 test/benchmark.py   # headless memory, idle CPU and commit throughput
```

The legacy compositor keeps its own recipe in `AGENTS.md`; with `libwlroots-dev`
installed here, `blood build` and its 44 tests run in this sandbox.
