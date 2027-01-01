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
| 3. Wire codec + object table | done, 16 tests in `native/` |
| 4. Transport + event loop | done for one client at a time: unix socket, framing, object model, request dispatch. `SCM_RIGHTS` and a multi-client poll loop are next. |
| 5. Core protocols | `wl_display`, `wl_registry`, `wl_compositor`, `wl_surface` done; `wl_shm`, `xdg_shell`, `layer_shell` pending |
| 6. Backend: DRM/KMS, GBM/EGL renderer, damage, frame callbacks | pending |
| 7. Input: evdev, keymaps, seat, pointer/keyboard routing | pending |
| 8. Desktop components: bar, launcher, notifications, screenshots | pending |
| 9. Remove wlroots, Lua and `bridge.c` | pending, gated on 4-7 |
| 10. Benchmarks and tuning | pending |

The current `main` branch still builds the wlroots compositor; nothing has been
removed yet. The native core grows beside it in `native/` until it can replace a
subsystem, so the project stays buildable the whole way.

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
| Lua 5.4 | replaceable | replaced by the Blood config parser already in `config.blood` |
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
- `native/display.blood`: the server itself. A unix socket, one object table per
  client, incremental framing across reads, and dispatch for
  `wl_display.get_registry`, `wl_registry.bind`, `wl_compositor.create_surface`,
  `wl_surface.commit`/`destroy` and `wl_display.sync`. It advertises
  `wl_compositor` 4, `wl_shm` 1, `wl_seat` 7 and `wl_output` 3, and drops a client
  that names a destroyed object.

`wl_shm` is advertised but its buffers do not exist yet: the pool request needs
file descriptors, which means `SCM_RIGHTS` in the transport first. Until then a
real toolkit can walk the registry and create a surface, but nothing paints.

Tests: 16 Blood unit tests, plus `native/test/protocol_smoke.py`, a client written
against the wire protocol itself. It connects, walks the registry, binds
`wl_compositor`, creates and commits a surface, round-trips a sync, destroys the
surface, and checks that a request on the destroyed id drops the connection.

## Blockers and exceptions

- **No DRM device or GPU in this container.** The KMS backend, atomic modesetting
  and EGL rendering cannot be verified here. They need hardware or a CI runner
  with a DRM node; the headless backend can be exercised anywhere.
- **The wlroots build cannot be rebuilt in this sandbox.** Only the runtime
  libraries are installed, not the development headers, so `bridge.c` does not
  compile here and the 44 existing tests cannot be re-run in place. The native
  package in `native/` is independent of that and runs fine.
- **XWayland** stays an external integration. It is an X server, not part of the
  compositor.
- **`libxkbcommon`** stays, for the reason given above.

## Building and testing the native core

```sh
export PATH="$HOME/bin:$HOME/.blood/bin:$PATH"   # clang 16 wrapper + blood
cd native
sh test/run.sh   # check, 16 unit tests, lint, build, then the socket client
```

The legacy compositor keeps its own recipe in `AGENTS.md`.
