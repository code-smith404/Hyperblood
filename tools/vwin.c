/*
 * vwin — a tiny xdg-shell toplevel test client with a popup, for hyprblood.
 *
 * It maps one plain application window (solid colour #2a9d8f, 480x320 until the
 * compositor configures it), logs what the compositor tells it, and opens an
 * xdg_popup (200x140, #e76f51) as a child of the window when you left-click
 * inside it. The popup is anchored at the click point (a 1x1 anchor rect,
 * anchor top-left, gravity bottom-right), so a click at window-local (x, y)
 * asks for a popup whose top-left corner is at (x, y) relative to the window.
 *
 *   vwin menu        popup with an xdg_popup grab, no constraint adjustment:
 *                    the compositor must keep the raw positioner position
 *   vwin flip        popup with flip_x|flip_y|slide_x|slide_y and a grab:
 *                    a click near the bottom-right corner must flip the popup
 *                    up and left so it stays on screen
 *   vwin nograb      popup without a grab: an outside click must still
 *                    dismiss it (the compositor sends popup_done)
 *   vwin reposition  popup without a grab; clicking an item inside it sends
 *                    xdg_popup.reposition (token 0x3333) with an anchor rect
 *                    at window-local (400, 100), which must move the popup to
 *                    window-origin + (400, 100) relative to the parent
 *   vwin move        no popup; a left press asks the compositor for an
 *                    interactive move with xdg_toplevel.move (the serial of the
 *                    press), the way a client-side title bar does
 *   vwin resize      no popup; a left press asks for an interactive resize with
 *                    xdg_toplevel.resize from the bottom-right corner
 *
 * Clicking inside the open popup logs the item click; clicking the window
 * while a popup is open closes it. Logs the toplevel configure size, the
 * popup configure, pointer enter on window/popup, popup_done, repositioned.
 *
 * Build: see tools/build.sh (shares the xdg-shell client code with vlayer).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct xdg_wm_base *wm_base;

/* window */
static struct wl_surface *surface;
static struct xdg_surface *win_xdg;
static struct xdg_toplevel *toplevel;
static struct wl_buffer *buffer;
static uint32_t colour = 0xff2a9d8f;
static uint32_t cur_w = 480, cur_h = 320;
static uint32_t cfg_w, cfg_h;
static uint32_t drawn_w, drawn_h;

/* popup + preset */
static int menu_mode;
static uint32_t popup_colour = 0xffe76f51;
static struct wl_surface *popup_wl;
static struct xdg_surface *popup_xdg;
static struct xdg_popup *popup;
static struct wl_buffer *popup_buf;
static uint32_t popup_w, popup_h;
static int popup_mapped;
static int menu_nograb;      /* do not ask for an xdg_popup grab */
static int reposition_mode;  /* clicking the popup sends xdg_popup.reposition */
static int repositioned_once;
static int move_mode;        /* left press calls xdg_toplevel.move */
static int resize_mode;      /* left press calls xdg_toplevel.resize (bottom-right) */
/* the generated header predates unset_maximized in the linked protocol code */
static inline void
hb_unset_maximized(struct xdg_toplevel *xdg_toplevel)
{
	wl_proxy_marshal_flags((struct wl_proxy *) xdg_toplevel,
			 XDG_TOPLEVEL_UNSET_MAXIMIZED, NULL, wl_proxy_get_version((struct wl_proxy *) xdg_toplevel), 0);
}
static int max_mode;         /* left press toggles xdg_toplevel.set_maximized */
static int maximize_on;
static int32_t anchor_x, anchor_y;
static uint32_t popup_adjust;

/* pointer state */
static struct wl_surface *ptr_surface;
static double ptr_x, ptr_y;

static void logline(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

static int create_shm_file(size_t size) {
	int fd = memfd_create("vwin-shm", MFD_CLOEXEC);
	if (fd < 0) return -1;
	if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
	return fd;
}

static struct wl_buffer *make_buffer(uint32_t col, uint32_t w, uint32_t h) {
	uint32_t stride = w * 4;
	size_t size = (size_t)stride * h;
	int fd = create_shm_file(size);
	if (fd < 0) return NULL;
	uint32_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) { close(fd); return NULL; }
	for (size_t i = 0; i < (size_t)w * h; i++) data[i] = col;
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
	struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, (int32_t)w, (int32_t)h, (int32_t)stride,
		WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	munmap(data, size);
	close(fd);
	return buf;
}

static void draw(void) {
	if (cur_w == 0 || cur_h == 0) return;
	if (buffer) wl_buffer_destroy(buffer);
	buffer = make_buffer(colour, cur_w, cur_h);
	if (!buffer) { logline("vwin: buffer allocation failed"); return; }
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, (int32_t)cur_w, (int32_t)cur_h);
	wl_surface_commit(surface);
	drawn_w = cur_w;
	drawn_h = cur_h;
}

/* ── popup ──────────────────────────────────────────────────────────────── */

static void menu_close(void) {
	repositioned_once = 0;
	if (popup) { xdg_popup_destroy(popup); popup = NULL; }
	if (popup_xdg) { xdg_surface_destroy(popup_xdg); popup_xdg = NULL; }
	if (popup_wl) { wl_surface_destroy(popup_wl); popup_wl = NULL; }
	if (popup_buf) { wl_buffer_destroy(popup_buf); popup_buf = NULL; }
	popup_w = popup_h = 0;
	popup_mapped = 0;
}

static void popup_handle_configure(void *data, struct xdg_popup *p, int32_t x, int32_t y,
		int32_t w, int32_t h) {
	(void)data; (void)p;
	popup_w = (uint32_t)w;
	popup_h = (uint32_t)h;
	logline("vwin: popup configure at %d,%d %dx%d", x, y, w, h);
}

static void popup_handle_popup_done(void *data, struct xdg_popup *p) {
	(void)data; (void)p;
	logline("vwin: popup done");
	menu_close();
}

static void popup_handle_repositioned(void *data, struct xdg_popup *p, uint32_t token) {
	(void)data; (void)p;
	logline("vwin: repositioned token=%u", token);
}

static const struct xdg_popup_listener popup_listener = {
	.configure = popup_handle_configure,
	.popup_done = popup_handle_popup_done,
	.repositioned = popup_handle_repositioned,
};

static void popup_xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
	(void)data;
	xdg_surface_ack_configure(xs, serial);
	if (popup_w == 0 || popup_h == 0 || !popup_wl) return;
	if (popup_buf) { wl_buffer_destroy(popup_buf); popup_buf = NULL; }
	popup_buf = make_buffer(popup_colour, popup_w, popup_h);
	if (!popup_buf) return;
	wl_surface_attach(popup_wl, popup_buf, 0, 0);
	wl_surface_damage_buffer(popup_wl, 0, 0, (int32_t)popup_w, (int32_t)popup_h);
	wl_surface_commit(popup_wl);
	if (!popup_mapped) {
		popup_mapped = 1;
		logline("vwin: popup mapped %ux%u", popup_w, popup_h);
	}
}

static const struct xdg_surface_listener popup_xdg_surface_listener = {
	.configure = popup_xdg_surface_configure,
};

static void menu_open(uint32_t grab_serial) {
	if (!wm_base || !win_xdg) { logline("vwin: no xdg_wm_base/window, cannot open a popup"); return; }
	popup_wl = wl_compositor_create_surface(compositor);
	popup_xdg = xdg_wm_base_get_xdg_surface(wm_base, popup_wl);
	xdg_surface_add_listener(popup_xdg, &popup_xdg_surface_listener, NULL);

	struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm_base);
	xdg_positioner_set_size(pos, 200, 140);
	xdg_positioner_set_anchor_rect(pos, anchor_x, anchor_y, 1, 1);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	if (popup_adjust != 0)
		xdg_positioner_set_constraint_adjustment(pos, popup_adjust);

	/* unlike a layer surface, an application popup gets its parent (the
	 * window's xdg_surface) directly in get_popup */
	popup = xdg_surface_get_popup(popup_xdg, win_xdg, pos);
	xdg_positioner_destroy(pos);
	xdg_popup_add_listener(popup, &popup_listener, NULL);

	/* grab before the initial commit: wlroots ends it when a press lands outside
	 * the popup, and sends popup_done so we can destroy it. nograb presets skip
	 * this so the compositor itself has to dismiss the popup on an outside click. */
	if (!menu_nograb && seat && grab_serial != 0) xdg_popup_grab(popup, seat, grab_serial);

	wl_surface_commit(popup_wl);
	logline("vwin: menu opened at %d,%d (%s grab)", anchor_x, anchor_y,
		(!menu_nograb && grab_serial != 0) ? "with" : "without");
}

/* ── window ─────────────────────────────────────────────────────────────── */

static void win_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
	(void)data;
	xdg_surface_ack_configure(xs, serial);
	if (cfg_w > 0 && cfg_h > 0) { cur_w = cfg_w; cur_h = cfg_h; }
	if (drawn_w != cur_w || drawn_h != cur_h) draw();
	logline("vwin: configured %ux%u", cur_w, cur_h);
}

static const struct xdg_surface_listener win_surface_listener = {
	.configure = win_surface_configure,
};

static void tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
		struct wl_array *states) {
	(void)data; (void)tl;
	if (w > 0 && h > 0) { cfg_w = (uint32_t)w; cfg_h = (uint32_t)h; }
	(void)states;
}

static void tl_close(void *data, struct xdg_toplevel *tl) {
	(void)data; (void)tl;
	logline("vwin: close requested");
	menu_close();
	exit(0);
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = tl_configure,
	.close = tl_close,
};

/* ── pointer ────────────────────────────────────────────────────────────── */

static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *s, wl_fixed_t sx, wl_fixed_t sy) {
	(void)data; (void)p; (void)serial;
	ptr_surface = s;
	ptr_x = wl_fixed_to_double(sx);
	ptr_y = wl_fixed_to_double(sy);
	if (s == surface) {
		logline("vwin: pointer enter window");
	} else if (popup_wl && s == popup_wl) {
		logline("vwin: pointer enter popup at %.0f,%.0f", ptr_x, ptr_y);
	}
}
static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
	(void)data; (void)p; (void)serial;
	if (s == surface) logline("vwin: pointer leave window");
	if (popup_wl && s == popup_wl) logline("vwin: pointer leave popup");
	if (ptr_surface == s) ptr_surface = NULL;
}
static void ptr_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
	(void)data; (void)p; (void)time;
	ptr_x = wl_fixed_to_double(sx);
	ptr_y = wl_fixed_to_double(sy);
}
static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state) {
	(void)data; (void)p; (void)time;
	if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;
	int on_win = ptr_surface && ptr_surface == surface;
	int on_popup = popup_wl && ptr_surface == popup_wl;
	logline("vwin: button evdev=%u on %s serial=%u", button,
		on_win ? "window" : on_popup ? "popup" : "other", serial);
	if (button != 0x110 /* BTN_LEFT */) return;
	/* client-initiated interactive move/resize: the client passes the serial of
	 * the press that started it, then the compositor drives the drag */
	if (max_mode && on_win) {
		/* toggle: ask to maximize when not maximized, otherwise to unmaximize */
		if (maximize_on) {
			hb_unset_maximized(toplevel);
			maximize_on = 0;
			logline("vwin: requested unmaximize");
		} else {
			xdg_toplevel_set_maximized(toplevel);
			maximize_on = 1;
			logline("vwin: requested maximize");
		}
		return;
	}
	if (move_mode && on_win && seat && serial != 0) {
		xdg_toplevel_move(toplevel, seat, serial);
		logline("vwin: requested interactive move");
		return;
	}
	if (resize_mode && on_win && seat && serial != 0) {
		xdg_toplevel_resize(toplevel, seat, serial,
			XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT);
		logline("vwin: requested interactive resize (bottom-right)");
		return;
	}
	if (!menu_mode) return;
	if (on_win) {
		if (popup) {
			logline("vwin: menu closed by clicking the window again");
			menu_close();
		} else {
			anchor_x = (int32_t)(ptr_x + 0.5);
			anchor_y = (int32_t)(ptr_y + 0.5);
			menu_open(serial);
		}
	} else if (on_popup) {
		logline("vwin: menu item clicked at %.0f,%.0f", ptr_x, ptr_y);
		if (!reposition_mode) {
			/* like a real menu: choosing an item closes the popup, destroying
			 * it on the client side while it still holds the grab */
			logline("vwin: menu closed by client");
			menu_close();
			return;
		}
		if (reposition_mode && !repositioned_once && popup &&
				xdg_popup_get_version(popup) >= XDG_POPUP_REPOSITION_SINCE_VERSION) {
			repositioned_once = 1;
			struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm_base);
			xdg_positioner_set_size(pos, 200, 140);
			xdg_positioner_set_anchor_rect(pos, 400, 100, 10, 10);
			xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
			xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
			xdg_popup_reposition(popup, pos, 0x3333);
			xdg_positioner_destroy(pos);
			logline("vwin: requested reposition token=%u", 0x3333);
		}
	}
}
static void ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value) {
	(void)data; (void)p; (void)time; (void)axis; (void)value;
}
static void ptr_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
	(void)data; (void)p; (void)src;
}
static void ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t t, uint32_t a) {
	(void)data; (void)p; (void)t; (void)a;
}
static void ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t a, int32_t d) {
	(void)data; (void)p; (void)a; (void)d;
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = ptr_enter,
	.leave = ptr_leave,
	.motion = ptr_motion,
	.button = ptr_button,
	.axis = ptr_axis,
	.frame = ptr_frame,
	.axis_source = ptr_axis_source,
	.axis_stop = ptr_axis_stop,
	.axis_discrete = ptr_axis_discrete,
};

/* ── keyboard ───────────────────────────────────────────────────────────── */

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd, uint32_t size) {
	(void)data; (void)kb; (void)format; (void)size;
	if (fd >= 0) close(fd);
}
static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *s,
		struct wl_array *keys) {
	(void)data; (void)kb; (void)serial; (void)s; (void)keys;
	logline("vwin: keyboard enter");
}
static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *s) {
	(void)data; (void)kb; (void)serial; (void)s;
	logline("vwin: keyboard leave");
}
static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time, uint32_t key,
		uint32_t state) {
	(void)data; (void)kb; (void)serial; (void)time;
	logline("vwin: key evdev=%u %s", key, state == WL_KEYBOARD_KEY_STATE_PRESSED ? "down" : "up");
}
static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
		uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
	(void)data; (void)kb; (void)serial; (void)dep; (void)lat; (void)lock; (void)group;
}
static void kb_repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
	(void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = kb_keymap,
	.enter = kb_enter,
	.leave = kb_leave,
	.key = kb_key,
	.modifiers = kb_modifiers,
	.repeat_info = kb_repeat,
};

/* ── registry / seat ────────────────────────────────────────────────────── */

static void seat_caps(void *data, struct wl_seat *s, uint32_t caps) {
	(void)data;
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
		pointer = wl_seat_get_pointer(s);
		wl_pointer_add_listener(pointer, &pointer_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
		keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
	}
}
static void seat_name(void *data, struct wl_seat *s, const char *name) {
	(void)data; (void)s; (void)name;
}
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps, .name = seat_name };

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
	(void)data;
	xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_base_listener = { .ping = wm_ping };

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
		const char *iface, uint32_t version) {
	(void)data;
	if (strcmp(iface, wl_compositor_interface.name) == 0) {
		compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
	} else if (strcmp(iface, wl_shm_interface.name) == 0) {
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (strcmp(iface, wl_seat_interface.name) == 0) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	} else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
		/* version 3 carries xdg_popup.reposition */
		wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 3 ? version : 3);
		xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
	}
}
static void registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
	(void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_remove,
};

int main(int argc, char **argv) {
	const char *mode = argc > 1 ? argv[1] : "menu";
	if (strcmp(mode, "menu") == 0) {
		menu_mode = 1;
	} else if (strcmp(mode, "flip") == 0) {
		menu_mode = 1;
		popup_adjust = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y;
	} else if (strcmp(mode, "nograb") == 0) {
		menu_mode = 1;
		menu_nograb = 1;
	} else if (strcmp(mode, "reposition") == 0) {
		menu_mode = 1;
		menu_nograb = 1;
		reposition_mode = 1;
	} else if (strcmp(mode, "move") == 0) {
		move_mode = 1;
	} else if (strcmp(mode, "maximize") == 0) {
		max_mode = 1;
	} else if (strcmp(mode, "resize") == 0) {
		resize_mode = 1;
	} else {
		fprintf(stderr, "usage: vwin menu|flip|nograb|reposition|move|resize\n");
		return 2;
	}

	display = wl_display_connect(NULL);
	if (!display) { fprintf(stderr, "vwin: cannot connect to the compositor\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!compositor || !shm || !wm_base) {
		fprintf(stderr, "vwin: compositor lacks wl_compositor, wl_shm or xdg_wm_base\n");
		return 1;
	}

	surface = wl_compositor_create_surface(compositor);
	win_xdg = xdg_wm_base_get_xdg_surface(wm_base, surface);
	xdg_surface_add_listener(win_xdg, &win_surface_listener, NULL);
	toplevel = xdg_surface_get_toplevel(win_xdg);
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_title(toplevel, "vwin");
	xdg_toplevel_set_app_id(toplevel, "vwin");
	wl_surface_commit(surface);
	logline("vwin: %s requested", mode);
	while (wl_display_dispatch(display) != -1) { }
	return 0;
}
