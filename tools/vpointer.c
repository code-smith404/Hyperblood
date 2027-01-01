/* vpointer.c — hyprblood test client for the virtual input protocols.
 *
 * The headless backend has no real pointer or keyboard, so this tiny client
 * speaks zwp_virtual_keyboard_v1 (to hold SUPER) and zwlr_virtual_pointer_v1
 * (to move, click and drag) against a running hyprblood. It is how the
 * SUPER + drag move / resize grabs are verified without hardware.
 *
 *   vpointer move <x> <y>
 *   vpointer click <logo|none> <left|right> <x> <y>
 *   vpointer drag <logo|none> <left|right> <x1> <y1> <x2> <y2> [steps] [extent_w] [extent_h]
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"

#define KEY_LEFTMETA 125 /* Linux evdev code, which is what the protocol sends */

static struct zwp_virtual_keyboard_manager_v1 *vk_mgr;
static struct zwlr_virtual_pointer_manager_v1 *vp_mgr;
static struct wl_seat *seat;

static void reg_global(void *data, struct wl_registry *r, uint32_t name,
                       const char *iface, uint32_t version) {
	(void)data; (void)version;
	if (!strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name)) {
		vk_mgr = wl_registry_bind(r, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name)) {
		vp_mgr = wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
	} else if (!strcmp(iface, wl_seat_interface.name) && !seat) {
		seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
	}
}
static void reg_remove(void *data, struct wl_registry *r, uint32_t name) {
	(void)data; (void)r; (void)name;
}
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static void seat_caps(void *data, struct wl_seat *s, uint32_t caps) {
	(void)data; (void)s; (void)caps;
}
static void seat_name(void *data, struct wl_seat *s, const char *name) {
	(void)data; (void)s; (void)name;
}
static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void step(struct wl_display *dpy, int ms) {
	wl_display_roundtrip(dpy);
	usleep((useconds_t)ms * 1000);
}

/* The virtual keyboard protocol leaves xkb state updates to the client, so we keep a
 * shadow xkb state here and forward its modifier mask with every key press. */
static struct xkb_state *vk_state;

static void vk_send_mods(struct zwp_virtual_keyboard_v1 *vk) {
	uint32_t depressed = xkb_state_serialize_mods(vk_state, XKB_STATE_MODS_DEPRESSED);
	zwp_virtual_keyboard_v1_modifiers(vk, depressed, 0, 0, 0);
}

static void vk_key(struct wl_display *dpy, struct zwp_virtual_keyboard_v1 *vk,
                   uint32_t evdev_code, int pressed) {
	zwp_virtual_keyboard_v1_key(vk, now_ms(), evdev_code,
		pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
	xkb_state_update_key(vk_state, evdev_code + 8,
		pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
	vk_send_mods(vk);
	step(dpy, 60);
}

/* Upload the default keymap to a fresh virtual keyboard so holding SUPER works. */
static struct zwp_virtual_keyboard_v1 *vk_open(struct wl_display *dpy) {
	struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	char *str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
	size_t len = strlen(str) + 1;
	int fd = memfd_create("hyprblood-keymap", MFD_CLOEXEC);
	if (fd < 0 || write(fd, str, len) != (ssize_t)len) {
		perror("keymap");
		exit(1);
	}
	struct zwp_virtual_keyboard_v1 *vk =
		zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vk_mgr, seat);
	zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, len);
	vk_state = xkb_state_new(km);
	free(str);
	xkb_keymap_unref(km);
	xkb_context_unref(ctx);
	step(dpy, 40);
	return vk;
}

static uint32_t button_code(const char *name) {
	if (!strcmp(name, "left")) return 0x110;  /* BTN_LEFT */
	if (!strcmp(name, "right")) return 0x111; /* BTN_RIGHT */
	return 0x112;                             /* BTN_MIDDLE */
}

int main(int argc, char **argv) {
	if (argc < 4) {
		fprintf(stderr,
			"usage: vpointer move <x> <y>\n"
			"       vpointer click <logo|none> <left|right> <x> <y>\n"
			"       vpointer drag <logo|none> <left|right> <x1> <y1> <x2> <y2> [steps] [w] [h]\n"
						"       vpointer key <logo|none> <evdev-code> [count]\n");
		return 2;
	}
	struct wl_display *dpy = wl_display_connect(NULL);
	if (!dpy) {
		fprintf(stderr, "vpointer: cannot connect to the compositor\n");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	if (seat) wl_seat_add_listener(seat, &seat_listener, NULL);
	if (!seat || !vp_mgr) {
		fprintf(stderr, "vpointer: compositor lacks wl_seat/zwlr_virtual_pointer_manager_v1\n");
		return 1;
	}
	if (!strcmp(argv[1], "drag") && !strcmp(argv[2], "logo") && !vk_mgr) {
		fprintf(stderr, "vpointer: compositor lacks zwp_virtual_keyboard_manager_v1\n");
		return 1;
	}
	if ((!strcmp(argv[1], "click") || !strcmp(argv[1], "key")) && !strcmp(argv[2], "logo") && !vk_mgr) {
		fprintf(stderr, "vpointer: compositor lacks zwp_virtual_keyboard_manager_v1\n");
		return 1;
	}

	struct zwlr_virtual_pointer_v1 *ptr =
		zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vp_mgr, seat);
	wl_display_roundtrip(dpy);

	const char *cmd = argv[1];
	int logo = !strcmp(argv[2], "logo");

	if (!strcmp(cmd, "key")) {
		/* tap an evdev code, optionally while SUPER is held, so every keybinding
		 * can be exercised without hardware */
		struct zwp_virtual_keyboard_v1 *vk = vk_open(dpy);
		uint32_t code = (uint32_t)atoi(argv[3]);
		int count = argc > 4 ? atoi(argv[4]) : 1;
		if (logo) vk_key(dpy, vk, KEY_LEFTMETA, 1);
		for (int i = 0; i < count; i++) {
			vk_key(dpy, vk, code, 1);
			vk_key(dpy, vk, code, 0);
		}
		if (logo) vk_key(dpy, vk, KEY_LEFTMETA, 0);
		step(dpy, 120);
	} else if (!strcmp(cmd, "move")) {
		int x = atoi(argv[2]), y = atoi(argv[3]);
		zwlr_virtual_pointer_v1_motion_absolute(ptr, now_ms(), (uint32_t)x, (uint32_t)y, 1280, 720);
		zwlr_virtual_pointer_v1_frame(ptr);
		step(dpy, 100);
	} else if (!strcmp(cmd, "click") || !strcmp(cmd, "drag")) {
		uint32_t btn;
		int x1, y1, x2, y2, steps;
		uint32_t ew, eh;
		if (!strcmp(cmd, "click")) {
			/* click <logo|none> <left|right> <x> <y> */
			btn = button_code(argv[3]);
			x1 = atoi(argv[4]);
			y1 = atoi(argv[5]);
			x2 = x1;
			y2 = y1;
			steps = 1;
			ew = 1280;
			eh = 720;
		} else {
			/* drag <logo|none> <left|right> <x1> <y1> <x2> <y2> [steps] [w] [h] */
			btn = button_code(argv[3]);
			x1 = atoi(argv[4]);
			y1 = atoi(argv[5]);
			x2 = atoi(argv[6]);
			y2 = atoi(argv[7]);
			steps = argc > 8 ? atoi(argv[8]) : 8;
			ew = argc > 9 ? (uint32_t)atoi(argv[9]) : 1280;
			eh = argc > 10 ? (uint32_t)atoi(argv[10]) : 720;
		}
		struct zwp_virtual_keyboard_v1 *vk = logo ? vk_open(dpy) : NULL;

		/* park the cursor on the starting point, then press SUPER */
		zwlr_virtual_pointer_v1_motion_absolute(ptr, now_ms(), (uint32_t)x1, (uint32_t)y1, ew, eh);
		zwlr_virtual_pointer_v1_frame(ptr);
		step(dpy, 120);
		if (vk) vk_key(dpy, vk, KEY_LEFTMETA, 1);
		/* button down: the compositor either starts a grab or passes the click on */
		zwlr_virtual_pointer_v1_button(ptr, now_ms(), btn, WL_POINTER_BUTTON_STATE_PRESSED);
		zwlr_virtual_pointer_v1_frame(ptr);
		step(dpy, 100);
		/* drag in small increments so motion events arrive like a real pointer */
		for (int i = 1; i <= steps; i++) {
			int x = x1 + (x2 - x1) * i / steps;
			int y = y1 + (y2 - y1) * i / steps;
			zwlr_virtual_pointer_v1_motion_absolute(ptr, now_ms(), (uint32_t)x, (uint32_t)y, ew, eh);
			zwlr_virtual_pointer_v1_frame(ptr);
			step(dpy, 30);
		}
		zwlr_virtual_pointer_v1_button(ptr, now_ms(), btn, WL_POINTER_BUTTON_STATE_RELEASED);
		zwlr_virtual_pointer_v1_frame(ptr);
		step(dpy, 80);
		if (vk) vk_key(dpy, vk, KEY_LEFTMETA, 0);
	} else {
		fprintf(stderr, "vpointer: unknown command %s\n", cmd);
		return 2;
	}
	wl_display_roundtrip(dpy);
	wl_display_disconnect(dpy);
	return 0;
}
