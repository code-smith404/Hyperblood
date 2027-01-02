# Working notes for agents

How to build, verify and change HyperBlood, plus the state of the work queue. Read
`README.md` first for what the project is; this file is the operational half.

## Toolchain in this sandbox

| What | Where |
| --- | --- |
| Blood compiler | `~/.blood/bin/blood` (0.0.30; add `~/.blood/bin` to `PATH`). Reinstall with `curl -fsSLO https://github.com/anomalyco/blood/raw/HEAD/tools/install/install.sh && sh install.sh`. |
| clang (Blood's native backend needs clang, not gcc) | system `clang` via `sudo apt-get install -y clang` (Debian 13 gives clang 19, which the 0.0.30 backend accepts); older images used a `~/bin/clang` wrapper over an extracted clang-16 |
| wlroots 0.15.1 | system `libwlroots-dev` 0.15.1 via `sudo apt-get install -y libwlroots-dev` (Debian 12) — the legacy `bridge.c` builds and its 44 tests run here |
| Chromium for site checks | `/usr/bin/chromium`, puppeteer-core in `/tmp/pptr` |

Put `~/bin` before `~/.blood/bin` on `PATH`: `export PATH="$HOME/bin:$HOME/.blood/bin:$PATH"`.

If `libwlroots-dev` is missing, install it first (`apt-get install -y
libwlroots-dev` on Debian 12); then the legacy compositor builds with `blood
build` and `blood test` runs 44/44. The native Blood core in `native/` has no
wlroots dependency at all: `sh native/test/run.sh`.

`proto/gen.sh` regenerates the checked-in `*-protocol.h` files with whatever
`wayland-protocols` the machine has, so a build dirties `proto/`. Always
`git checkout -- proto/` after building; those regenerated headers are not part of
any change.

## Build and test

```sh
export PATH="$HOME/bin:$HOME/.blood/bin:$PATH"
blood build                                                        # -> ./hyprblood
blood test                                                         # expect 44/44
blood lint                                                         # expect 0 findings
git checkout -- proto/
```

That build needs the wlroots **development headers** (`libwlroots-dev`); without
them `blood build` stops in `bridge.c`. The native core below has no such
dependency.

```sh
sh native/test/run.sh   # check, 87 unit tests, lint, build, socket client
```

`native/test/protocol_smoke.py` is the interesting one: it is a Wayland client
written against the wire protocol, so it proves the Blood server end to end
without libwayland on either side.

Stricter C check (what clang 20+ and gcc 14+ enforce by default, and what
`package.blood` now passes on purpose):

```sh
clang -fsyntax-only -Wall -Wextra -Werror=incompatible-pointer-types \
  -Werror=compare-distinct-pointer-types -I/usr/include/libdrm \
  -I/usr/include/pixman-1 -Iproto bridge.c
```

## Running it headless

```sh
export XDG_RUNTIME_DIR=/tmp/xdgH && rm -rf $XDG_RUNTIME_DIR && mkdir -p $XDG_RUNTIME_DIR && chmod 700 $XDG_RUNTIME_DIR
env -u DBUS_SESSION_BUS_ADDRESS WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1 \
  LD_LIBRARY_PATH=/opt/wlr015/lib/x86_64-linux-gnu HYPRBLOOD_DEFAULTS=$PWD/defaults ./hyprblood &
WAYLAND_DISPLAY=wayland-0 grim /tmp/shot.png          # capture
WAYLAND_DISPLAY=wayland-0 tools/vpointer click logo left 100 100   # virtual input
```

Nested instead of headless: `WLR_BACKENDS=wayland` (inside any Wayland session) or
`WLR_BACKENDS=x11` (needs `DISPLAY`). `WLR_HEADLESS_OUTPUTS=2` exercises multi-output.

## Where behaviour lives

Policy is in `.blood`; `bridge.c` only reads wlroots objects and calls the exported
handlers (`hb_blood_*` in `compositor.blood`). Keep it that way: a fix that adds
layout or focus logic to `bridge.c` is in the wrong file. Pure policy
(`layout.blood`, `layers.blood`, `popups.blood`, `config.blood`) is unit-testable
without a hub; anything touching `Hub` needs a running compositor.

## Branding

`artifacts/branding/logo.png` is the official HyperBlood mark (512x512 RGBA, transparent)
and the only logo asset in the project. Every other copy — `logo.webp`, the favicon set,
`social-preview.png`, `site/` and `web/public/` — is that file scaled with Lanczos, never
redrawn, recoloured, cropped or given text. The README documents each size. The website
repository `hyperblood.web` carries its own byte-identical copy in `public/logo.png`.
`defaults/wallpaper.png` puts the same mark at 16% opacity on the dark-red gradient.

## State (2026-12-31)

Branch `fix/debian13-install-and-bar` on `code-smith404/Hyperblood` carries, on top
of `main`:

1. installer fixes for Debian 13 / Ubuntu 24.04 (missing `clang-16`,
   `libwlroots-dev`), `cmake` in the wlroots build deps, README notes
2. `defaults/start.sh` gives waybar a session bus via `dbus-run-session` when the
   session has none
3. `bridge.c`: view surfaces typed as `struct wlr_surface *` (clang 20+ rejected
   the old `struct wl_surface *`), enum casts name the wlroots enums, and
   `package.blood` turns both pointer diagnostics into errors
4. `bridge.c`: `wlr_output::destroy` is handled — the output leaves the layout
   (which lets the scene drop its scene output), the node is freed, the backdrop
   is re-measured and Blood is handed the surviving output
5. `bridge.c`: SIGTERM/SIGINT stop the loop like `SUPER+Esc`, and `hb_destroy`
   unlinks the Wayland socket and its `.lock` file

Verified in this container: `blood test` 44/44, `blood lint` 0 findings, strict
clang clean, headless run paints bar and wallpaper, two headless outputs both
paint, SIGTERM/SIGINT exit 0 with a clean runtime dir. Not verified here: a real
DRM/libinput session, VT switching, seatd/logind handover, monitor hotplug (no
backend in this container removes an output at runtime, so the destroy path is
argued from wlroots 0.15 source rather than exercised).

## Native core state (2027-01)

`native/` is the Blood-only replacement core, built beside the wlroots compositor:

- `wire.blood` codec + `object.blood` table + `transport.blood` (`SCM_RIGHTS` over a
  per-server mmap region; hand-written cmsghdr; read-only `map_shared`/`unmap`
  for shm pools) + `display.blood` (poll loop, up to 16 clients, wl_shm maps
  pools, `wl_shm.format` events, surface attach/damage/frame/commit, blit on
  commit, `wl_buffer.release`, `wl_callback.done`, optional PPM snapshot path
  `display <socket> [snapshot.ppm] [bar,launcher,notices|all] [x,y,w,h]`) + `render.blood` (pure software canvas/blit/
  PPM rules over byte buffers) + `shell.blood` (column and layer placement
  geometry) + `input.blood` (evdev record decode, key/modifier/button/pointer
  state as pure logic, module-private until the device loop wires it)
  + `font.blood` (5x7 bitmap font) + `desktop.blood` (bar, launcher,
  notifications, screenshot crop), all unit-tested headlessly.
- `sh native/test/run.sh` runs check, 87 unit tests, lint (0 findings), build, and
  `test/protocol_smoke.py` (raw-wire client: registry, surface, sync, fd passing,
  shm, two concurrent clients, protocol-error drops, a 2x2 coloured shm commit
  checked pixel-for-pixel in the PPM snapshot including a clipped attach, two
  tiled toplevels and a layer-shell bar, the desktop bar/launcher/notification
  pixels with `all`, and a cropped screenshot region).
- xdg_shell (wm_base/positioner/surface/toplevel/popup) and zwlr_layer_shell_v1
  are implemented with configure/ack_configure, tiled column placement and
  anchored layer placement; wl_output/wl_seat info sent on bind.
- `native/test/benchmark.py` measures the server headlessly (idle 4.3 MiB RSS /
  3.1 MiB PSS / 0.00% CPU; 141 full-frame 1280x720 commits/s; numbers and
  caveats in `docs/native-migration.md`).
- Desktop layer: `display <socket> [snapshot] [bar,launcher,notices|all] [x,y,w,h]`;
  with `bar`, toplevels tile below the bar (y=32) and `set_title` is stored in
  `Toplevel.title` ([u8; 40], so the struct is 88 bytes and hits the allowed
  `large_copy_struct` advice); notifications raise on toplevel map and expire
  after 24 commits; the region arg writes a cropped screenshot snapshot.
- Phase 9 partial: Lua 5.4 is removed from the legacy compositor — `bridge.c` Lua
  pass + `hb_lua_config`/`hb_str_free`, `main.blood` externs, `compositor.blood`
  Lua config path, `package.blood` libs, `install.sh` packages, and
  `defaults/config.lua` is now plain `defaults/config`. `config.lua` is no longer
  read. Verified: legacy `blood build`, 44/44 tests, 0 lint, `ldd` has no liblua.
  Still linked: wlroots, libwayland-server, `bridge.c`.
- Native config support: `native/config.blood` (legacy syntax, evdev key
  codes, 11 tests), `native/spawn.blood` (`fork`/`execve` via `/bin/sh`,
  `reap` with `waitpid(WNOHANG)` and a scratch status mapping), `display.blood`
  8th arg / `HYPRBLOOD_CONFIG`, `exec-once`, gaps via `shell.tile_rect_gapped`,
  binding actions (spawn, close, quit, focus/swap, fullscreen, float,
  workspace, movetoworkspace, reload), Toplevel ws/rank/floating/fullscreen.
  `protocol_smoke.py` passes a zero-gap config to older scenarios and has
  `run_config` and `run_lua_config` scenarios. 87 native tests, 0 lint.
- Lua config subset: `native/luaconf.blood` (pure Blood, no liblua; comments,
  strings, concat, local, numeric for, tostring, os.getenv, tables, bind,
  exec_once, globals) compiling to plain config lines; `config.parse_lua` /
  `parse_with_env` sniff Lua content, `.lua` paths force it; xkb
  layout/variant/options validated and turned into keymap text by
  `keymap.build`, reload resends keymaps to existing keyboards, `kb_repeat`
  applied with EVIOCSREP at device open. Smoke `run_lua_config` covers exec,
  keymap text, reload to a new layout, gaps, spawn and quit.
- Still blocked: DRM/KMS+GBM/EGL hardware path (no DRM node here), real
  `/dev/input` + libinput/libseat device acquisition, XWayland, multi-output,
  window rules, wider protocol surface, and deleting wlroots/`bridge.c`.
  Details: `docs/native-migration.md`.

## Next candidates

- `hb_status_ws` writes through `fopen(tmp)` in `/tmp` when `XDG_RUNTIME_DIR` is
  unset, so a pre-created symlink at that path is followed. Open with
  `O_NOFOLLOW|O_CREAT|O_TRUNC, 0600` instead.
- The website repo (`code-smith404/hyperblood.web`) is the marketing site; its
  `dist/` is committed, so rebuild it after any source change.
- Untested pure logic worth covering: `first_on_ws`, `dismiss_outside_popups`,
  `popup_parent_box`, `apply_exclusive` on the left/bottom edges, config parsing
  for out-of-range `gaps` and duplicate `exec-once`.

## Native progress (2027-01, commit 2f1974d + tuning)

- Phase 7 device loop: server takes an optional 6th arg (event node or FIFO),
  reads 24-byte input_event records in the poll loop, feeds `session.feed` and
  routes key/motion/button/axis/frame to the focused client; FIFO smoke test in
  `native/test/protocol_smoke.py` (`run_device`).
- Phase 6 software KMS: `native/drm.blood` (7th arg = card node), ioctl structs
  built byte-by-byte in an mmap scratch region; ioctl numbers verified against
  libdrm headers, parsing/mode selection unit-tested; dead/missing card falls
  back to headless. `ioctl` added to native/package.blood ffi symbols.
- Phase 10 tuning: `test/run.sh` builds `blood build --release --opt 3`;
  compositor blits straight from the mapped shm pool via `render.blit_raw`
  (row line buffer + bulk copy). Benchmark: 295 frames/s (was 127), client
  peak RSS 7.7 MiB (was 11.4).
- Phase 9 config support landed in commit 1d38bef + 2df8425 (native parser,
  exec-once/spawn, all bind actions, child reaping), then Lua subset +
  applied keymap/repeat (luaconf.blood, config.parse_lua/parse_with_env,
  keymap.build, reload resends keymaps, EVIOCSREP). Still blocked on native
  parity: XWayland, multi-output, window rules, wider protocol surface. Gap
  list lives in `docs/native-migration.md` Blockers.
- Sandbox resets wipe the toolchain: reinstall Blood via the install.sh URL and
  `sudo -n apt-get update && sudo -n apt-get install -y clang-16`, then
  `ln -sf /usr/bin/clang-16 ~/bin/clang`.
