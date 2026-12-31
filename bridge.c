/* hyprblood/bridge.c — the C side of hyprblood.
 *
 * A thin binding layer over wlroots 0.15: it opens the display, backend, renderer,
 * scene graph, xdg-shell, seat, cursor and keyboard/xkb plumbing (the parts that
 * wlroots only exposes as structs, listeners and macros), and calls back into Blood
 * for every compositor decision. No layout, focus or workspace policy lives here;
 * that is all in the .blood files.
 */
#define _GNU_SOURCE
#define WLR_USE_UNSTABLE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>
#include "wlr-layer-shell-unstable-v1-protocol.h"

/* Event handlers exported by Blood (hyprblood/compositor.blood). Each one receives the
 * Blood `State *` first, then plain C values. Blood makes every policy decision. */
extern void hb_blood_output(void *s, uint64_t output);
extern void hb_blood_view_map(void *s, uint64_t view);
extern void hb_blood_view_unmap(void *s, uint64_t view);
extern void hb_blood_view_destroy(void *s, uint64_t view);
extern void hb_blood_request_move(void *s, uint64_t view);
extern void hb_blood_request_resize(void *s, uint64_t view, uint32_t edges);
extern int32_t hb_blood_key(void *s, uint64_t device, uint32_t keycode, uint32_t state,
                            uint32_t time, uint32_t mods);
extern void hb_blood_motion(void *s, uint32_t time);
extern void hb_blood_button(void *s, uint32_t time, uint32_t button, uint32_t state,
                            uint64_t view, uint64_t layer, uint32_t mods);
extern void hb_blood_layer_new(void *s, uint64_t layer);
extern void hb_blood_layer_commit(void *s, uint64_t layer);
extern void hb_blood_layer_map(void *s, uint64_t layer);
extern void hb_blood_layer_unmap(void *s, uint64_t layer);
extern void hb_blood_layer_destroy(void *s, uint64_t layer);

uint64_t hb_layer_at(uint64_t hub, double x, double y);

struct hb_hub;
struct hb_view;
struct hb_output;
struct hb_kb;
struct hb_layer;

/* must match LayerInfo in hyprblood/layers.blood (hb_layer_read fills this) */
struct hb_layer_info {
	uint32_t mapped, layer, anchor, kb;
	int32_t exclusive, margin_top, margin_right, margin_bottom, margin_left;
	int32_t desired_w, desired_h, x, y, w, h;
};

struct hb_listener {
	struct wl_list link;
	struct wl_listener l;
	void *ctx;
	void *cb;
};

struct hb_hub {
	struct wl_display *display;
	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_scene *scene;
	struct wlr_scene_tree *layer_trees[4]; /* background, bottom, top, overlay */
	struct wlr_scene_tree *window_tree;    /* views sit between bottom and top layers */
	struct wlr_output_layout *layout;
	struct wlr_xdg_shell *xdg_shell;
	struct wlr_layer_shell_v1 *layer_shell;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wlr_seat *seat;
	char socket[64];
	struct wl_list views, outputs, keyboards, layers, listeners;
	struct hb_view *focused;
	struct hb_layer *kb_layer; /* layer surface holding the keyboard, if any */
	struct wl_listener new_output, new_xdg_surface, new_input;
	void *blood;
};

struct hb_view {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_xdg_surface *xdg;
	struct wlr_scene_node *node;
	struct wl_listener map, unmap, destroy, request_move, request_resize;
};

struct hb_output {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_output *wlr;
	struct wl_listener frame;
};

struct hb_kb {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_input_device *device;
	struct wl_listener modifiers, key;
};

struct hb_layer {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_layer_surface_v1 *wlr;
	struct wlr_scene_node *node;
	int32_t x, y, w, h;     /* last box Blood asked for */
	uint32_t cfg_w, cfg_h;  /* last size sent in a configure event */
	int configured_once;
	struct wl_listener commit, map, unmap, destroy;
};

static inline uint64_t up(void *p) { return (uint64_t)(uintptr_t)p; }
static inline void *as(uint64_t v) { return (void *)(uintptr_t)v; }

/* ── views ─────────────────────────────────────────────────────────────── */

static void view_map(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_view *v = wl_container_of(l, v, map);
	if (v->hub->blood) hb_blood_view_map(v->hub->blood, up(v));
}

static void view_unmap(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_view *v = wl_container_of(l, v, unmap);
	if (v->hub->focused == v) v->hub->focused = NULL;
	if (v->hub->blood) hb_blood_view_unmap(v->hub->blood, up(v));
}

static void view_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_view *v = wl_container_of(l, v, destroy);
	struct hb_hub *hub = v->hub;
	wl_list_remove(&v->map.link);
	wl_list_remove(&v->unmap.link);
	wl_list_remove(&v->destroy.link);
	wl_list_remove(&v->request_move.link);
	wl_list_remove(&v->request_resize.link);
	wl_list_remove(&v->link);
	if (hub->focused == v) hub->focused = NULL;
	uint64_t id = up(v);
	free(v);
	if (hub->blood) hb_blood_view_destroy(hub->blood, id);
}

static void view_request_move(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_view *v = wl_container_of(l, v, request_move);
	if (v->hub->blood) hb_blood_request_move(v->hub->blood, up(v));
}

static void view_request_resize(struct wl_listener *l, void *data) {
	struct wlr_xdg_toplevel_resize_event *ev = data;
	struct hb_view *v = wl_container_of(l, v, request_resize);
	if (v->hub->blood) hb_blood_request_resize(v->hub->blood, up(v), ev->edges);
}

static void handle_new_xdg_surface(struct wl_listener *l, void *data) {
	struct hb_hub *hub = wl_container_of(l, hub, new_xdg_surface);
	struct wlr_xdg_surface *xs = data;
	if (xs->role == WLR_XDG_SURFACE_ROLE_POPUP) {
		/* a popup belongs to a view (menus, tooltips) or to a layer surface (bar
		 * menus). The scene graph places a popup node at popup->geometry relative
		 * to its parent node, so a bar menu lands at the bar's origin plus the
		 * positioner result, and follows the bar when the bar moves. */
		struct wlr_surface *ps = xs->popup->parent;
		if (!ps) return;
		if (wlr_surface_is_layer_surface(ps)) {
			struct wlr_layer_surface_v1 *plr = wlr_layer_surface_v1_from_wlr_surface(ps);
			struct hb_layer *pl = plr ? plr->data : NULL;
			if (pl && pl->node) xs->data = wlr_scene_xdg_surface_create(pl->node, xs);
		} else if (wlr_surface_is_xdg_surface(ps)) {
			struct wlr_xdg_surface *parent = wlr_xdg_surface_from_wlr_surface(ps);
			if (parent && parent->data) xs->data = wlr_scene_xdg_surface_create(parent->data, xs);
		}
		return;
	}
	if (xs->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL) return;
	struct hb_view *v = calloc(1, sizeof(*v));
	if (!v) return;
	v->hub = hub;
	v->xdg = xs;
	v->node = wlr_scene_xdg_surface_create(&hub->window_tree->node, xs);
	v->node->data = v;
	xs->data = v->node;
	v->map.notify = view_map; wl_signal_add(&xs->events.map, &v->map);
	v->unmap.notify = view_unmap; wl_signal_add(&xs->events.unmap, &v->unmap);
	v->destroy.notify = view_destroy; wl_signal_add(&xs->events.destroy, &v->destroy);
	v->request_move.notify = view_request_move;
	wl_signal_add(&xs->toplevel->events.request_move, &v->request_move);
	v->request_resize.notify = view_request_resize;
	wl_signal_add(&xs->toplevel->events.request_resize, &v->request_resize);
	wl_list_insert(&hub->views, &v->link);
}

int32_t hb_view_set_position(uint64_t view, int32_t x, int32_t y) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	wlr_scene_node_set_position(v->node, x, y);
	return 0;
}

int32_t hb_view_set_size(uint64_t view, int32_t w, int32_t h) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	wlr_xdg_toplevel_set_size(v->xdg, w, h);
	return 0;
}

int32_t hb_view_set_floating_size(uint64_t view, int32_t w, int32_t h) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	wlr_xdg_toplevel_set_size(v->xdg, w, h);
	return 0;
}

int32_t hb_view_set_fullscreen(uint64_t view, int32_t on) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	wlr_xdg_toplevel_set_fullscreen(v->xdg, on != 0);
	return 0;
}

int32_t hb_view_set_activated(uint64_t view, int32_t on) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	wlr_xdg_toplevel_set_activated(v->xdg, on != 0);
	return 0;
}

int32_t hb_view_close(uint64_t view) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	wlr_xdg_toplevel_send_close(v->xdg);
	return 0;
}

/* geometry = x, y, width, height as an out array of 4 int32s */
int32_t hb_view_geometry(uint64_t view, int32_t *out) {
	struct hb_view *v = as(view);
	if (!v || !out) return -1;
	struct wlr_box box = {0};
	wlr_xdg_surface_get_geometry(v->xdg, &box);
	out[0] = box.x; out[1] = box.y; out[2] = box.width; out[3] = box.height;
	return 0;
}

int32_t hb_view_title(uint64_t view, char *buf, size_t len) {
	struct hb_view *v = as(view);
	if (!v || !buf || len == 0) return 0;
	const char *t = v->xdg->toplevel->title ? v->xdg->toplevel->title : "";
	int32_t n = (int32_t)strlen(t);
	if ((size_t)n > len - 1) n = (int32_t)(len - 1);
	memcpy(buf, t, (size_t)n);
	buf[n] = '\0';
	return n;
}

/* ── focus ─────────────────────────────────────────────────────────────── */

int32_t hb_focus_view(uint64_t hub_, uint64_t view) {
	struct hb_hub *hub = as(hub_);
	struct hb_view *v = as(view);
	/* if a layer surface holds the keyboard, a view must still be re-entered */
	if (hub->focused == v && !hub->kb_layer) return 0;
	if (hub->focused) wlr_xdg_toplevel_set_activated(hub->focused->xdg, false);
	hub->focused = v;
	hub->kb_layer = NULL;
	if (!v) {
		wlr_seat_keyboard_notify_clear_focus(hub->seat);
		return 0;
	}
	wlr_scene_node_raise_to_top(v->node);
	wlr_xdg_toplevel_set_activated(v->xdg, true);
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(hub->seat);
	if (kb) {
		wlr_seat_keyboard_notify_enter(hub->seat, v->xdg->surface,
			kb->keycodes, kb->num_keycodes, &kb->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(hub->seat, v->xdg->surface, NULL, 0, NULL);
	}
	return 0;
}

/* topmost view at layout coordinates lx, ly; 0 when none */
uint64_t hb_view_at(uint64_t hub_, double lx, double ly) {
	struct hb_hub *hub = as(hub_);
	double sx = 0, sy = 0;
	struct wlr_scene_node *node = wlr_scene_node_at(&hub->scene->node, lx, ly, &sx, &sy);
	if (!node || node->type != WLR_SCENE_NODE_SURFACE) return 0;
	while (node && !node->data) node = node->parent;
	return node ? up(node->data) : 0;
}

/* ── pointer ───────────────────────────────────────────────────────────── */

double hb_cursor_x(uint64_t hub_) { return ((struct hb_hub *)as(hub_))->cursor->x; }
double hb_cursor_y(uint64_t hub_) { return ((struct hb_hub *)as(hub_))->cursor->y; }

void hb_cursor_warp(uint64_t hub_, double x, double y) {
	struct hb_hub *hub = as(hub_);
	wlr_cursor_warp_absolute(hub->cursor, NULL, x, y);
}

/* send pointer enter/motion to whatever is under the cursor; returns the view */
uint64_t hb_pointer_motion(uint64_t hub_, uint32_t time) {
	struct hb_hub *hub = as(hub_);
	double sx = 0, sy = 0;
	double lx = hub->cursor->x, ly = hub->cursor->y;
	struct wlr_scene_node *node = wlr_scene_node_at(&hub->scene->node, lx, ly, &sx, &sy);
	struct wlr_surface *surface = NULL;
	uint64_t view = 0;
	if (node && node->type == WLR_SCENE_NODE_SURFACE) {
		surface = wlr_scene_surface_from_node(node)->surface;
		struct wlr_scene_node *n = node;
		while (n && !n->data) n = n->parent;
		if (n) view = up(n->data);
	}
	if (!view) {
		wlr_xcursor_manager_set_cursor_image(hub->cursor_mgr, "left_ptr", hub->cursor);
	}
	if (surface) {
		wlr_seat_pointer_notify_enter(hub->seat, surface, sx, sy);
		wlr_seat_pointer_notify_motion(hub->seat, time, sx, sy);
	} else {
		wlr_seat_pointer_clear_focus(hub->seat);
	}
	return view;
}

void hb_pointer_button_forward(uint64_t hub_, uint32_t time, uint32_t button, uint32_t state) {
	struct hb_hub *hub = as(hub_);
	wlr_seat_pointer_notify_button(hub->seat, time, button, (enum wl_pointer_button_state)state);
}

void hb_pointer_axis(uint64_t hub_, uint32_t time, uint32_t orientation, double delta,
                     int32_t delta_discrete, uint32_t source) {
	struct hb_hub *hub = as(hub_);
	wlr_seat_pointer_notify_axis(hub->seat, time, (enum wl_pointer_axis)orientation, delta,
		delta_discrete, (enum wl_pointer_axis_source)source);
}

static void on_cursor_motion(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx; /* hub pointer stored directly */
	struct wlr_event_pointer_motion *ev = data;
	wlr_cursor_move(hub->cursor, ev->device, ev->delta_x, ev->delta_y);
	if (hub->blood) hb_blood_motion(hub->blood, ev->time_msec);
}

static void on_cursor_motion_absolute(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	struct wlr_event_pointer_motion_absolute *ev = data;
	wlr_cursor_warp_absolute(hub->cursor, ev->device, ev->x, ev->y);
	if (hub->blood) hb_blood_motion(hub->blood, ev->time_msec);
}

static void on_cursor_button(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	struct wlr_event_pointer_button *ev = data;
	uint64_t view = 0, layer = 0;
	if (ev->state == WLR_BUTTON_PRESSED) {
		view = hb_view_at(up(hub), hub->cursor->x, hub->cursor->y);
		if (!view) layer = hb_layer_at(up(hub), hub->cursor->x, hub->cursor->y);
	}
	uint32_t mods = 0;
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(hub->seat);
	if (kb) mods = wlr_keyboard_get_modifiers(kb);
	if (hub->blood) hb_blood_button(hub->blood, ev->time_msec, ev->button, ev->state, view, layer, mods);
	else wlr_seat_pointer_notify_button(hub->seat, ev->time_msec, ev->button,
		(enum wl_pointer_button_state)ev->state);
}

static void on_cursor_axis(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	struct wlr_event_pointer_axis *ev = data;
	hb_pointer_axis(up(hub), ev->time_msec, ev->orientation, ev->delta, ev->delta_discrete, ev->source);
}

static void on_cursor_frame(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	wlr_seat_pointer_notify_frame(hub->seat);
}

/* ── seat convenience listeners (no Blood decision needed) ─────────────── */

static void on_request_set_cursor(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	struct wlr_seat_pointer_request_set_cursor_event *ev = data;
	if (hub->seat->pointer_state.focused_client == ev->seat_client)
		wlr_cursor_set_surface(hub->cursor, ev->surface, ev->hotspot_x, ev->hotspot_y);
}

static void on_request_set_selection(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	struct wlr_seat_request_set_selection_event *ev = data;
	wlr_seat_set_selection(hub->seat, ev->source, ev->serial);
}

/* ── output ────────────────────────────────────────────────────────────── */

static void on_output_frame(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_output *o = wl_container_of(l, o, frame);
	struct wlr_scene_output *so = wlr_scene_get_scene_output(o->hub->scene, o->wlr);
	if (!so) return;
	wlr_scene_output_commit(so);
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(so, &now);
}

static void handle_new_output(struct wl_listener *l, void *data) {
	struct hb_hub *hub = wl_container_of(l, hub, new_output);
	struct wlr_output *wlr_output = data;
	wlr_output_init_render(wlr_output, hub->allocator, hub->renderer);
	struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
	if (mode) {
		wlr_output_set_mode(wlr_output, mode);
		wlr_output_enable(wlr_output, true);
		if (!wlr_output_commit(wlr_output)) return;
	} else {
		wlr_output_enable(wlr_output, true);
		wlr_output_commit(wlr_output);
	}
	struct hb_output *o = calloc(1, sizeof(*o));
	if (!o) return;
	o->hub = hub;
	o->wlr = wlr_output;
	o->frame.notify = on_output_frame;
	wl_signal_add(&wlr_output->events.frame, &o->frame);
	wl_list_insert(&hub->outputs, &o->link);
	wlr_output_layout_add_auto(hub->layout, wlr_output);
	if (hub->blood) hb_blood_output(hub->blood, up(o));
}

int32_t hb_output_width(uint64_t output) {
	struct hb_output *o = as(output);
	int32_t w = 0, h = 0;
	if (!o) return 0;
	wlr_output_effective_resolution(o->wlr, &w, &h);
	return w;
}

int32_t hb_output_height(uint64_t output) {
	struct hb_output *o = as(output);
	int32_t w = 0, h = 0;
	if (!o) return 0;
	wlr_output_effective_resolution(o->wlr, &w, &h);
	return h;
}

/* ── input devices & keyboard ──────────────────────────────────────────── */

static void on_kb_modifiers(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_kb *kb = wl_container_of(l, kb, modifiers);
	wlr_seat_set_keyboard(kb->hub->seat, kb->device);
	wlr_seat_keyboard_notify_modifiers(kb->hub->seat, &kb->device->keyboard->modifiers);
}

static void on_kb_key(struct wl_listener *l, void *data) {
	struct hb_kb *kb = wl_container_of(l, kb, key);
	struct hb_hub *hub = kb->hub;
	struct wlr_event_keyboard_key *ev = data;
	uint32_t mods = wlr_keyboard_get_modifiers(kb->device->keyboard);
	const xkb_keysym_t *syms = NULL;
	int nsyms = xkb_state_key_get_syms(kb->device->keyboard->xkb_state, ev->keycode + 8, &syms);
	int handled = 0;
	if (hub->blood && nsyms > 0 && (mods & (WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)) &&
	    ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		/* pass the XKB keysym: layout-independent, and works for virtual keyboards */
		handled = hb_blood_key(hub->blood, up(kb->device), (uint32_t)syms[0], ev->state,
		                       ev->time_msec, mods);
	}
	if (handled) return;
	wlr_seat_set_keyboard(hub->seat, kb->device);
	wlr_seat_keyboard_notify_key(hub->seat, ev->time_msec, ev->keycode, ev->state);
}

static void setup_keyboard(struct hb_hub *hub, struct wlr_input_device *dev) {
	struct xkb_context *xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(xctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	wlr_keyboard_set_keymap(dev->keyboard, keymap);
	xkb_keymap_unref(keymap);
	xkb_context_unref(xctx);
	wlr_keyboard_set_repeat_info(dev->keyboard, 25, 600);
	struct hb_kb *kb = calloc(1, sizeof(*kb));
	kb->hub = hub;
	kb->device = dev;
	kb->modifiers.notify = on_kb_modifiers;
	wl_signal_add(&dev->keyboard->events.modifiers, &kb->modifiers);
	kb->key.notify = on_kb_key;
	wl_signal_add(&dev->keyboard->events.key, &kb->key);
	wlr_seat_set_keyboard(hub->seat, dev);
	wl_list_insert(&hub->keyboards, &kb->link);
}

static void handle_new_input(struct wl_listener *l, void *data) {
	struct hb_hub *hub = wl_container_of(l, hub, new_input);
	struct wlr_input_device *dev = data;
	if (dev->type == WLR_INPUT_DEVICE_KEYBOARD) {
		setup_keyboard(hub, dev);
	} else if (dev->type == WLR_INPUT_DEVICE_POINTER) {
		wlr_cursor_attach_input_device(hub->cursor, dev);
	}
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&hub->keyboards)) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	wlr_seat_set_capabilities(hub->seat, caps);
}

/* virtual keyboards (wlr-virtual-keyboard, e.g. wtype) arrive here, not on the backend */
static void on_new_virtual_keyboard(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	struct wlr_virtual_keyboard_v1 *vk = data;
	setup_keyboard(hub, &vk->input_device);
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD;
	wlr_seat_set_capabilities(hub->seat, caps);
}

/* virtual pointers (wlr-virtual-pointer, e.g. the test client in tools/) */
static void on_new_virtual_pointer(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	struct wlr_virtual_pointer_v1_new_pointer_event *ev = data;
	wlr_cursor_attach_input_device(hub->cursor, &ev->new_pointer->input_device);
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&hub->keyboards)) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	wlr_seat_set_capabilities(hub->seat, caps);
}

/* ── layer shell: bars, launchers, wallpapers ──────────────────────────── */

static void layer_commit(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_layer *hl = wl_container_of(l, hl, commit);
	struct wlr_layer_surface_v1 *lr = hl->wlr;
	unsigned li = lr->current.layer <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY ?
		lr->current.layer : ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
	struct wlr_scene_tree *want = hl->hub->layer_trees[li];
	if (hl->node->parent != &want->node) {
		wlr_scene_node_reparent(hl->node, &want->node);
	}
	if (hl->hub->blood) hb_blood_layer_commit(hl->hub->blood, up(hl));
}

static void layer_map(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_layer *hl = wl_container_of(l, hl, map);
	if (hl->hub->blood) hb_blood_layer_map(hl->hub->blood, up(hl));
}

static void layer_unmap(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_layer *hl = wl_container_of(l, hl, unmap);
	/* wlroots forgets the configure when a surface unmaps; we must send a new one */
	hl->configured_once = 0;
	if (hl->hub->kb_layer == hl) hl->hub->kb_layer = NULL;
	if (hl->hub->blood) hb_blood_layer_unmap(hl->hub->blood, up(hl));
}

static void layer_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_layer *hl = wl_container_of(l, hl, destroy);
	struct hb_hub *hub = hl->hub;
	wl_list_remove(&hl->commit.link);
	wl_list_remove(&hl->map.link);
	wl_list_remove(&hl->unmap.link);
	wl_list_remove(&hl->destroy.link);
	wl_list_remove(&hl->link);
	if (hub->kb_layer == hl) hub->kb_layer = NULL;
	uint64_t id = up(hl);
	free(hl);
	if (hub->blood) hb_blood_layer_destroy(hub->blood, id);
}

static void on_new_layer_surface(struct wl_listener *l, void *data) {
	struct hb_listener *b = wl_container_of(l, b, l);
	struct hb_hub *hub = b->ctx;
	struct wlr_layer_surface_v1 *lr = data;
	if (!lr->output) {
		if (wl_list_empty(&hub->outputs)) return;
		struct hb_output *o = wl_container_of(hub->outputs.next, o, link);
		lr->output = o->wlr;
	}
	struct hb_layer *hl = calloc(1, sizeof(*hl));
	if (!hl) return;
	hl->hub = hub;
	hl->wlr = lr;
	lr->data = hl;
	unsigned li = lr->current.layer <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY ?
		lr->current.layer : ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
	hl->node = wlr_scene_subsurface_tree_create(&hub->layer_trees[li]->node, lr->surface);
	hl->commit.notify = layer_commit;
	wl_signal_add(&lr->surface->events.commit, &hl->commit);
	hl->map.notify = layer_map;
	wl_signal_add(&lr->events.map, &hl->map);
	hl->unmap.notify = layer_unmap;
	wl_signal_add(&lr->events.unmap, &hl->unmap);
	hl->destroy.notify = layer_destroy;
	wl_signal_add(&lr->events.destroy, &hl->destroy);
	wl_list_insert(&hub->layers, &hl->link);
	if (hub->blood) hb_blood_layer_new(hub->blood, up(hl));
}

/* Blood reads the current protocol state of a layer surface into out */
int32_t hb_layer_read(uint64_t layer, struct hb_layer_info *out) {
	struct hb_layer *hl = as(layer);
	if (!hl || !out) return -1;
	struct wlr_layer_surface_v1 *lr = hl->wlr;
	out->mapped = lr->mapped ? 1 : 0;
	out->layer = lr->current.layer;
	out->anchor = lr->current.anchor;
	out->kb = lr->current.keyboard_interactive;
	out->exclusive = lr->current.exclusive_zone;
	out->margin_top = (int32_t)lr->current.margin.top;
	out->margin_right = (int32_t)lr->current.margin.right;
	out->margin_bottom = (int32_t)lr->current.margin.bottom;
	out->margin_left = (int32_t)lr->current.margin.left;
	out->desired_w = (int32_t)lr->current.desired_width;
	out->desired_h = (int32_t)lr->current.desired_height;
	out->x = hl->x;
	out->y = hl->y;
	out->w = hl->w;
	out->h = hl->h;
	return 0;
}

/* Blood decided the box: move the scene node and send a configure when the size changed */
int32_t hb_layer_configure(uint64_t layer, int32_t x, int32_t y, int32_t w, int32_t h) {
	struct hb_layer *hl = as(layer);
	if (!hl) return -1;
	hl->x = x; hl->y = y; hl->w = w; hl->h = h;
	wlr_scene_node_set_position(hl->node, x, y);
	if (w <= 0 || h <= 0) return 0;
	if (!hl->configured_once || hl->cfg_w != (uint32_t)w || hl->cfg_h != (uint32_t)h) {
		wlr_layer_surface_v1_configure(hl->wlr, (uint32_t)w, (uint32_t)h);
		hl->cfg_w = (uint32_t)w;
		hl->cfg_h = (uint32_t)h;
		hl->configured_once = 1;
	}
	return 0;
}

/* Blood gives the keyboard to a layer surface (on) or takes it away (off) */
int32_t hb_layer_focus(uint64_t layer, int32_t on) {
	struct hb_layer *hl = as(layer);
	if (!hl) return -1;
	struct hb_hub *hub = hl->hub;
	if (on) {
		struct wlr_keyboard *kb = wlr_seat_get_keyboard(hub->seat);
		if (kb) {
			wlr_seat_keyboard_notify_enter(hub->seat, hl->wlr->surface,
				kb->keycodes, kb->num_keycodes, &kb->modifiers);
		} else {
			wlr_seat_keyboard_notify_enter(hub->seat, hl->wlr->surface, NULL, 0, NULL);
		}
		hub->kb_layer = hl;
	} else if (hub->kb_layer == hl) {
		hub->kb_layer = NULL;
		wlr_seat_keyboard_notify_clear_focus(hub->seat);
	}
	return 0;
}

/* Ask a layer surface to close: sends the protocol's `closed` event. The client
 * destroys its surface in response, which comes back through layer_unmap and
 * layer_destroy. Sending it is a Blood decision (SUPER+Q on a layer holding the
 * keyboard, or quitting). */
int32_t hb_layer_close(uint64_t layer) {
	struct hb_layer *hl = as(layer);
	if (!hl || !hl->wlr || !hl->wlr->resource) return -1;
	zwlr_layer_surface_v1_send_closed(hl->wlr->resource);
	return 0;
}

/* layer surface (or one of its popups) under layout coordinates x, y; 0 when none */
uint64_t hb_layer_at(uint64_t hub_, double x, double y) {
	struct hb_hub *hub = as(hub_);
	double sx = 0, sy = 0;
	struct wlr_scene_node *node = wlr_scene_node_at(&hub->scene->node, x, y, &sx, &sy);
	if (!node || node->type != WLR_SCENE_NODE_SURFACE) return 0;
	struct wlr_surface *surface = wlr_scene_surface_from_node(node)->surface;
	int depth = 0;
	while (surface && depth < 8) {
		if (wlr_surface_is_layer_surface(surface)) {
			struct wlr_layer_surface_v1 *lr = wlr_layer_surface_v1_from_wlr_surface(surface);
			return (lr && lr->data) ? up(lr->data) : 0;
		}
		if (!wlr_surface_is_xdg_surface(surface)) break;
		struct wlr_xdg_surface *xs = wlr_xdg_surface_from_wlr_surface(surface);
		if (xs->role == WLR_XDG_SURFACE_ROLE_POPUP && xs->popup && xs->popup->parent) {
			surface = xs->popup->parent;
			depth++;
		} else {
			break;
		}
	}
	return 0;
}

/* ── registration ──────────────────────────────────────────────────────── */

/* `target` is a wl_signal inside the hub's objects; we only accept the names below */
static void attach(struct hb_hub *hub, struct wl_signal *sig, wl_notify_func_t fn, void *cb) {
	struct hb_listener *b = calloc(1, sizeof(*b));
	b->l.notify = fn;
	b->ctx = hub;
	b->cb = cb;
	wl_signal_add(sig, &b->l);
	wl_list_insert(&hub->listeners, &b->link);
}

/* forward helpers Blood calls when an event is not a compositor binding */
void hb_key_forward(uint64_t hub_, uint64_t device, uint32_t time, uint32_t keycode, uint32_t state) {
	struct hb_hub *hub = as(hub_);
	struct wlr_input_device *dev = as(device);
	if (dev) wlr_seat_set_keyboard(hub->seat, dev);
	wlr_seat_keyboard_notify_key(hub->seat, time, keycode, state);
}

void hb_log(const char *msg) {
	fprintf(stderr, "hyprblood: %s\n", msg);
	fflush(stderr);
}

/* rounded cursor position, so Blood does not need float-to-int casts */
int32_t hb_round(double v) {
	return (int32_t)(v < 0 ? v - 0.5 : v + 0.5);
}

/* ── lifecycle ─────────────────────────────────────────────────────────── */

uint64_t hb_create(void) {
	wlr_log_init(WLR_INFO, NULL);
	struct hb_hub *hub = calloc(1, sizeof(*hub));
	if (!hub) return 0;
	wl_list_init(&hub->views);
	wl_list_init(&hub->outputs);
	wl_list_init(&hub->keyboards);
	wl_list_init(&hub->layers);
	wl_list_init(&hub->listeners);

	hub->display = wl_display_create();
	if (!hub->display) goto fail;
	hub->backend = wlr_backend_autocreate(hub->display);
	if (!hub->backend) goto fail;
	hub->renderer = wlr_renderer_autocreate(hub->backend);
	if (!hub->renderer) goto fail;
	wlr_renderer_init_wl_display(hub->renderer, hub->display);
	hub->allocator = wlr_allocator_autocreate(hub->backend, hub->renderer);
	if (!hub->allocator) goto fail;
	wlr_compositor_create(hub->display, hub->renderer);
	wlr_data_device_manager_create(hub->display);
	wlr_screencopy_manager_v1_create(hub->display);
	hub->layout = wlr_output_layout_create();
	wlr_xdg_output_manager_v1_create(hub->display, hub->layout);
	hub->new_output.notify = handle_new_output;
	wl_signal_add(&hub->backend->events.new_output, &hub->new_output);
	hub->scene = wlr_scene_create();
	wlr_scene_attach_output_layout(hub->scene, hub->layout);
	/* back-to-front stacking: background, bottom, views, top, overlay */
	hub->layer_trees[0] = wlr_scene_tree_create(&hub->scene->node);
	hub->layer_trees[1] = wlr_scene_tree_create(&hub->scene->node);
	hub->window_tree = wlr_scene_tree_create(&hub->scene->node);
	hub->layer_trees[2] = wlr_scene_tree_create(&hub->scene->node);
	hub->layer_trees[3] = wlr_scene_tree_create(&hub->scene->node);
	hub->xdg_shell = wlr_xdg_shell_create(hub->display);
	hub->new_xdg_surface.notify = handle_new_xdg_surface;
	wl_signal_add(&hub->xdg_shell->events.new_surface, &hub->new_xdg_surface);
	hub->layer_shell = wlr_layer_shell_v1_create(hub->display);
	attach(hub, &hub->layer_shell->events.new_surface, on_new_layer_surface, NULL);
	hub->cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(hub->cursor, hub->layout);
	hub->cursor_mgr = wlr_xcursor_manager_create(NULL, 24);
	wlr_xcursor_manager_load(hub->cursor_mgr, 1);
	attach(hub, &hub->cursor->events.motion, on_cursor_motion, NULL);
	attach(hub, &hub->cursor->events.motion_absolute, on_cursor_motion_absolute, NULL);
	attach(hub, &hub->cursor->events.button, on_cursor_button, NULL);
	attach(hub, &hub->cursor->events.axis, on_cursor_axis, NULL);
	attach(hub, &hub->cursor->events.frame, on_cursor_frame, NULL);
	hub->new_input.notify = handle_new_input;
	wl_signal_add(&hub->backend->events.new_input, &hub->new_input);
	hub->seat = wlr_seat_create(hub->display, "seat0");
	struct wlr_virtual_keyboard_manager_v1 *vk_mgr = wlr_virtual_keyboard_manager_v1_create(hub->display);
	attach(hub, &vk_mgr->events.new_virtual_keyboard, on_new_virtual_keyboard, NULL);
	struct wlr_virtual_pointer_manager_v1 *vp_mgr = wlr_virtual_pointer_manager_v1_create(hub->display);
	attach(hub, &vp_mgr->events.new_virtual_pointer, on_new_virtual_pointer, NULL);
	attach(hub, &hub->seat->events.request_set_cursor, on_request_set_cursor, NULL);
	attach(hub, &hub->seat->events.request_set_selection, on_request_set_selection, NULL);
	return up(hub);
fail:
	if (hub->display) wl_display_destroy(hub->display);
	free(hub);
	return 0;
}

int32_t hb_start(uint64_t hub_, void *state) {
	struct hb_hub *hub = as(hub_);
	/* attach the Blood State before the backend starts: headless outputs are
	 * announced from inside wlr_backend_start */
	hub->blood = state;
	if (!wlr_backend_start(hub->backend)) return 0;
	return 1;
}

const char *hb_socket(uint64_t hub_) {
	struct hb_hub *hub = as(hub_);
	const char *s = wl_display_add_socket_auto(hub->display);
	if (!s) return NULL;
	snprintf(hub->socket, sizeof(hub->socket), "%s", s);
	setenv("WAYLAND_DISPLAY", hub->socket, 1);
	return hub->socket;
}

int32_t hb_run(uint64_t hub_, void *state) {
	struct hb_hub *hub = as(hub_);
	if (!hub || !state) return 0;
	hub->blood = state;
	wl_display_run(hub->display);
	return 1;
}

void hb_terminate(uint64_t hub_) {
	struct hb_hub *hub = as(hub_);
	wl_display_flush_clients(hub->display);
	wl_display_terminate(hub->display);
}

void hb_destroy(uint64_t hub_) {
	struct hb_hub *hub = as(hub_);
	if (!hub) return;
	wl_display_destroy_clients(hub->display);
	wl_display_destroy(hub->display);
}

/* run a shell command detached (fork + sh -c), returns child pid or -1 */
int32_t hb_spawn(const char *cmd) {
	if (!cmd) return -1;
	pid_t pid = fork();
	if (pid == 0) {
		execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	return (int32_t)pid;
}
