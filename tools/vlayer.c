/*
 * vlayer — a tiny layer-shell test client for hyprblood (bars, panels, launchers).
 *
 * It draws a solid colour, asks for the layer/anchors/size/margins/keyboard
 * interactivity of a named preset, logs what the compositor tells it, and for
 * keyboard-interactive modes logs key events so a test can prove where the
 * keyboard went.
 *
 *   vlayer bar       top layer, top|left|right, exclusive 30, 0x30, #27a39b
 *   vlayer bottom    top layer, bottom|left|right, exclusive 40, 0x40, #264653
 *   vlayer corner    overlay, top|right, 120x80, margin 8, exclusive 0, #e9c46a
 *   vlayer launcher  overlay, centred 400x300, exclusive keyboard, #e76f51
 *   vlayer prompt    top layer, centred 320x120, on-demand keyboard, #4a4e69
 *   vlayer menu      top layer bar button 180x32 at top-left, exclusive 32, on-demand
 *                    keyboard, #6d597a; a left click opens an xdg_popup menu (200x140,
 *                    #b56576) below it with an xdg_popup grab, clicking a menu item
 *                    logs it, clicking outside dismisses the popup, clicking the
 *                    button again closes it. Logs the layer-shell `closed` event.
 *   vlayer flip      bottom-left button bar (180x32, exclusive 32) whose popup is
 *                    anchored below the bar with flip_y|slide_y: the compositor
 *                    must flip it above the bar (configure at 0,-140).
 *   vlayer slide     full-width bottom bar with a button at the right edge; its popup
 *                    (220x140) asks for slide_x|flip_y|slide_y and must land at
 *                    x=1060 above the bar (configure at 1060,-140).
 *   vlayer nograb    like menu, but the popup never calls xdg_popup.grab: an outside
 *                    click must still dismiss it (compositor sends popup_done).
 *   vlayer reposition  full-width top bar whose non-grabbing popup starts at 0,32;
 *                    clicking the popup sends xdg_popup.reposition with token 0x2222
 *                    to an anchor rect at x=600 and logs the repositioned token and
 *                    the new configure (600,32).
 *
 * Build: see tools/build.sh (runs wayland-scanner on proto/wlr-layer-shell-unstable-v1.xml).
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
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct xdg_wm_base *wm_base;

static struct wl_surface *surface;
static struct zwlr_layer_surface_v1 *layer_surface;
static struct wl_buffer *buffer;
static uint32_t colour = 0xff27a39b;
static uint32_t cur_w, cur_h;

/* pointer state */
static struct wl_surface *ptr_surface;
static double ptr_x, ptr_y;

/* menu preset + its popup */
static int menu_mode;
static uint32_t menu_colour = 0xffb56576;
static struct wl_surface *popup_wl;
static struct xdg_surface *popup_xdg;
static struct xdg_popup *popup;
static struct wl_buffer *popup_buf;
static uint32_t popup_w, popup_h;
static int popup_mapped;

/* popup request parameters (set per preset) + flags */
static int menu_nograb;      /* do not ask for an xdg_popup grab */
static int reposition_mode;  /* clicking the popup sends xdg_popup.reposition */
static int repositioned_once;
static uint32_t popup_req_w = 200, popup_req_h = 140;
static int32_t popup_ax, popup_ay, popup_aw = 180, popup_ah = 32;
static uint32_t popup_anchor = XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
static uint32_t popup_gravity = XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
static uint32_t popup_adjust;

/* preset */
static uint32_t req_width, req_height;
static int32_t margin_t, margin_r, margin_b, margin_l;

static void logline(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

static int create_shm_file(size_t size) {
	int fd = memfd_create("vlayer-shm", MFD_CLOEXEC);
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
	if (!buffer) { logline("vlayer: buffer allocation failed"); return; }
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, (int32_t)cur_w, (int32_t)cur_h);
	wl_surface_commit(surface);
}

/* ── popup (bar menu) ───────────────────────────────────────────────────── */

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
	logline("vlayer: popup configure at %d,%d %dx%d", x, y, w, h);
}

static void popup_handle_popup_done(void *data, struct xdg_popup *p) {
	(void)data; (void)p;
	logline("vlayer: popup done");
	menu_close();
}

static void popup_handle_repositioned(void *data, struct xdg_popup *p, uint32_t token) {
	(void)data; (void)p;
	logline("vlayer: repositioned token=%u", token);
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
	popup_buf = make_buffer(menu_colour, popup_w, popup_h);
	if (!popup_buf) return;
	wl_surface_attach(popup_wl, popup_buf, 0, 0);
	wl_surface_damage_buffer(popup_wl, 0, 0, (int32_t)popup_w, (int32_t)popup_h);
	wl_surface_commit(popup_wl);
	if (!popup_mapped) {
		popup_mapped = 1;
		logline("vlayer: popup mapped %ux%u", popup_w, popup_h);
	}
}

static const struct xdg_surface_listener popup_xdg_surface_listener = {
	.configure = popup_xdg_surface_configure,
};

static void menu_open(uint32_t grab_serial) {
	if (!wm_base) { logline("vlayer: compositor has no xdg_wm_base, cannot open a popup"); return; }
	popup_wl = wl_compositor_create_surface(compositor);
	popup_xdg = xdg_wm_base_get_xdg_surface(wm_base, popup_wl);
	xdg_surface_add_listener(popup_xdg, &popup_xdg_surface_listener, NULL);

	struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm_base);
	xdg_positioner_set_size(pos, (int32_t)popup_req_w, (int32_t)popup_req_h);
	xdg_positioner_set_anchor_rect(pos, popup_ax, popup_ay, popup_aw, popup_ah);
	xdg_positioner_set_anchor(pos, popup_anchor);
	xdg_positioner_set_gravity(pos, popup_gravity);
	if (popup_adjust != 0)
		xdg_positioner_set_constraint_adjustment(pos, popup_adjust);

	/* the layer-shell protocol: create the popup with a NULL parent, then hand it
	 * to the layer surface before its initial commit */
	popup = xdg_surface_get_popup(popup_xdg, NULL, pos);
	xdg_positioner_destroy(pos);
	xdg_popup_add_listener(popup, &popup_listener, NULL);
	zwlr_layer_surface_v1_get_popup(layer_surface, popup);

	/* grab before the initial commit: wlroots ends it when a press lands outside
	 * the popup, and sends popup_done so we can destroy it. nograb presets skip
	 * this so the compositor itself has to dismiss the popup on an outside click. */
	if (!menu_nograb && seat && grab_serial != 0) xdg_popup_grab(popup, seat, grab_serial);

	wl_surface_commit(popup_wl);
	logline("vlayer: menu opened (%s grab)", (!menu_nograb && grab_serial != 0) ? "with" : "without");
}

/* ── pointer ────────────────────────────────────────────────────────────── */

static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *s, wl_fixed_t sx, wl_fixed_t sy) {
	(void)data; (void)p; (void)serial;
	ptr_surface = s;
	ptr_x = wl_fixed_to_double(sx);
	ptr_y = wl_fixed_to_double(sy);
	if (s == surface) {
		logline("vlayer: pointer enter layer surface");
	} else if (popup_wl && s == popup_wl) {
		logline("vlayer: pointer enter popup at %.0f,%.0f", ptr_x, ptr_y);
	}
}
static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
	(void)data; (void)p; (void)serial;
	if (s == surface) logline("vlayer: pointer leave layer surface");
	if (popup_wl && s == popup_wl) logline("vlayer: pointer leave popup");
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
	int on_layer = ptr_surface && ptr_surface == surface;
	int on_popup = popup_wl && ptr_surface == popup_wl;
	logline("vlayer: button evdev=%u on %s serial=%u", button,
		on_layer ? "layer surface" : on_popup ? "popup" : "other", serial);
	if (!menu_mode || button != 0x110 /* BTN_LEFT */) return;
	if (on_layer) {
		if (popup) {
			logline("vlayer: menu closed by clicking the button again");
			menu_close();
		} else {
			menu_open(serial);
		}
	} else if (on_popup) {
		logline("vlayer: menu item clicked at %.0f,%.0f", ptr_x, ptr_y);
		if (reposition_mode && !repositioned_once && popup &&
				xdg_popup_get_version(popup) >= XDG_POPUP_REPOSITION_SINCE_VERSION) {
			repositioned_once = 1;
			struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm_base);
			xdg_positioner_set_size(pos, 200, 140);
			xdg_positioner_set_anchor_rect(pos, 600, 0, 120, 32);
			xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
			xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
			xdg_popup_reposition(popup, pos, 0x2222);
			xdg_positioner_destroy(pos);
			logline("vlayer: requested reposition token=%u", 0x2222);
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

/* ── layer surface ──────────────────────────────────────────────────────── */

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial,
		uint32_t width, uint32_t height) {
	(void)data;
	cur_w = width;
	cur_h = height;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	logline("vlayer: configured %ux%u", width, height);
	draw();
}

static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
	(void)data;
	logline("vlayer: closed by compositor");
	menu_close();
	zwlr_layer_surface_v1_destroy(ls);
	layer_surface = NULL;
	if (surface) { wl_surface_destroy(surface); surface = NULL; }
	if (buffer) { wl_buffer_destroy(buffer); buffer = NULL; }
	wl_display_flush(display);
	exit(0);
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
	.configure = ls_configure,
	.closed = ls_closed,
};

/* ── keyboard ───────────────────────────────────────────────────────────── */

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd, uint32_t size) {
	(void)data; (void)kb; (void)format; (void)size;
	if (fd >= 0) close(fd);
}
static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *s,
		struct wl_array *keys) {
	(void)data; (void)kb; (void)serial; (void)s; (void)keys;
	logline("vlayer: keyboard enter");
}
static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *s) {
	(void)data; (void)kb; (void)serial; (void)s;
	logline("vlayer: keyboard leave");
}
static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time, uint32_t key,
		uint32_t state) {
	(void)data; (void)kb; (void)serial; (void)time;
	logline("vlayer: key evdev=%u %s", key, state == WL_KEYBOARD_KEY_STATE_PRESSED ? "down" : "up");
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
	} else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
		/* version 4 carries keyboard interactivity "on_demand" (value 2) */
		layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, version < 4 ? version : 4);
	} else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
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
	const char *mode = argc > 1 ? argv[1] : "bar";
	uint32_t layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
	uint32_t anchor = 0;
	int32_t exclusive = 0;
	uint32_t kb = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
	const char *ns = "vlayer";

	if (strcmp(mode, "bar") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
		exclusive = 30;
		req_height = 30;
		colour = 0xff27a39b;
	} else if (strcmp(mode, "bottom") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
		exclusive = 40;
		req_height = 40;
		colour = 0xff264653;
	} else if (strcmp(mode, "corner") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
		anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
		req_width = 120;
		req_height = 80;
		margin_t = 8;
		margin_r = 8;
		colour = 0xffe9c46a;
	} else if (strcmp(mode, "launcher") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
		anchor = 0; /* centred */
		req_width = 400;
		req_height = 300;
		kb = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE;
		ns = "launcher";
		colour = 0xffe76f51;
	} else if (strcmp(mode, "prompt") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		anchor = 0; /* centred */
		req_width = 320;
		req_height = 120;
		kb = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND;
		ns = "prompt";
		colour = 0xff4a4e69;
	} else if (strcmp(mode, "menu") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
		exclusive = 32;
		req_width = 180;
		req_height = 32;
		kb = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND;
		ns = "menu";
		colour = 0xff6d597a;
		menu_mode = 1;
	} else if (strcmp(mode, "nograb") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
		exclusive = 32;
		req_width = 180;
		req_height = 32;
		kb = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND;
		ns = "nograb";
		colour = 0xff6d597a;
		menu_mode = 1;
		menu_nograb = 1;
	} else if (strcmp(mode, "flip") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
		exclusive = 32;
		req_width = 180;
		req_height = 32;
		ns = "flip";
		colour = 0xff9b5de5;
		menu_mode = 1;
		/* anchored below the bottom bar, but asks to flip and slide */
		popup_adjust = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y;
	} else if (strcmp(mode, "slide") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
		exclusive = 32;
		req_width = 0;
		req_height = 32;
		ns = "slide";
		colour = 0xff00bbf9;
		menu_mode = 1;
		/* button at the right edge of the full-width bar */
		popup_ax = 1200;
		popup_ay = 0;
		popup_aw = 80;
		popup_ah = 32;
		popup_req_w = 220;
		popup_req_h = 140;
		popup_adjust = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y |
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y;
	} else if (strcmp(mode, "reposition") == 0) {
		layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
		exclusive = 32;
		req_width = 0;
		req_height = 32;
		ns = "reposition";
		colour = 0xfff15bb5;
		menu_mode = 1;
		menu_nograb = 1;
		reposition_mode = 1;
	} else {
		fprintf(stderr, "usage: vlayer bar|bottom|corner|launcher|prompt|menu|nograb|flip|slide|reposition\n");
		return 2;
	}

	display = wl_display_connect(NULL);
	if (!display) { fprintf(stderr, "vlayer: cannot connect to the compositor\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(display);
	wl_display_roundtrip(display);
	if (!compositor || !shm || !layer_shell) {
		fprintf(stderr, "vlayer: compositor is missing wl_compositor, wl_shm or zwlr_layer_shell_v1\n");
		return 1;
	}

	surface = wl_compositor_create_surface(compositor);
	layer_surface = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surface, NULL, layer, ns);
	zwlr_layer_surface_v1_set_anchor(layer_surface, anchor);
	zwlr_layer_surface_v1_set_exclusive_zone(layer_surface, exclusive);
	zwlr_layer_surface_v1_set_size(layer_surface, req_width, req_height);
	zwlr_layer_surface_v1_set_margin(layer_surface, margin_t, margin_r, margin_b, margin_l);
	zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, kb);
	zwlr_layer_surface_v1_add_listener(layer_surface, &ls_listener, NULL);
	wl_surface_commit(surface);
	logline("vlayer: %s requested", mode);

	while (wl_display_dispatch(display) != -1) {
	}
	return 0;
}
