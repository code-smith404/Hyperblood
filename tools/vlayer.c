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

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static struct zwlr_layer_shell_v1 *layer_shell;

static struct wl_surface *surface;
static struct zwlr_layer_surface_v1 *layer_surface;
static struct wl_buffer *buffer;
static uint32_t colour = 0xff27a39b;
static uint32_t cur_w, cur_h;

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

static struct wl_buffer *make_buffer(uint32_t w, uint32_t h) {
	uint32_t stride = w * 4;
	size_t size = (size_t)stride * h;
	int fd = create_shm_file(size);
	if (fd < 0) return NULL;
	uint32_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) { close(fd); return NULL; }
	for (size_t i = 0; i < (size_t)w * h; i++) data[i] = colour;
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
	buffer = make_buffer(cur_w, cur_h);
	if (!buffer) { logline("vlayer: buffer allocation failed"); return; }
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, (int32_t)cur_w, (int32_t)cur_h);
	wl_surface_commit(surface);
}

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
	(void)data; (void)ls;
	logline("vlayer: closed by compositor");
	exit(0);
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
	.configure = ls_configure,
	.closed = ls_closed,
};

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

static void seat_caps(void *data, struct wl_seat *s, uint32_t caps) {
	(void)data;
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
		keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
	}
}
static void seat_name(void *data, struct wl_seat *s, const char *name) {
	(void)data; (void)s; (void)name;
}
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps, .name = seat_name };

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
	} else {
		fprintf(stderr, "usage: vlayer bar|bottom|corner|launcher|prompt\n");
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
