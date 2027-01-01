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
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <dlfcn.h>
#include <wayland-server-core.h>
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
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
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/xwayland.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>
#include "wlr-layer-shell-unstable-v1-protocol.h"
#include "xdg-shell-protocol.h"

/* wlroots 0.15 creates the xdg_wm_base global at version 2, so clients cannot
 * bind v3 and use xdg_popup.reposition. Interpose wl_global_create (called by
 * libwlroots through the PLT) and advertise xdg_wm_base at version 3; wlroots
 * creates every xdg resource at the bound version and our popup vtable handles
 * the extra reposition request. Everything else passes through untouched. */
struct wl_global *wl_global_create(struct wl_display *display,
		const struct wl_interface *interface, int version, void *data,
		wl_global_bind_func_t bind) {
	static struct wl_global *(*real_create)(struct wl_display *,
		const struct wl_interface *, int, void *, wl_global_bind_func_t);
	if (!real_create) {
		real_create = (struct wl_global *(*)(struct wl_display *,
			const struct wl_interface *, int, void *, wl_global_bind_func_t))
			dlsym(RTLD_NEXT, "wl_global_create");
		if (!real_create) return NULL;
	}
	if (interface && interface->name && strcmp(interface->name, "xdg_wm_base") == 0 && version < 3) {
		version = 3;
	}
	return real_create(display, interface, version, data, bind);
}

/* Event handlers exported by Blood (hyprblood/compositor.blood). Each one receives the
 * Blood `State *` first, then plain C values. Blood makes every policy decision. */
extern void hb_blood_output(void *s, uint64_t output);
extern void hb_blood_view_map(void *s, uint64_t view);
extern void hb_blood_view_unmap(void *s, uint64_t view);
extern void hb_blood_view_destroy(void *s, uint64_t view);
extern void hb_blood_request_move(void *s, uint64_t view);
extern void hb_blood_request_resize(void *s, uint64_t view, uint32_t edges);
extern void hb_blood_request_maximize(void *s, uint64_t view, uint32_t on);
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
extern void hb_blood_popup_new(void *s, uint64_t popup);
extern void hb_blood_popup_destroy(void *s, uint64_t popup);
extern void hb_blood_popup_reposition(void *s, uint64_t popup, uint32_t token);
extern int32_t hb_blood_reload(void *s, uint32_t signo);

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
	struct wlr_scene_rect *bg;             /* built-in backdrop behind the background layer */
	struct wlr_output_layout *layout;
	struct wlr_xdg_shell *xdg_shell;
	struct wlr_compositor *compositor;
	struct wlr_xwayland *xwayland;
	struct wlr_layer_shell_v1 *layer_shell;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wlr_seat *seat;
	char socket[64];
	struct wl_list views, outputs, keyboards, layers, popups, listeners, x11_or;
	struct hb_view *focused;
	struct hb_layer *kb_layer; /* layer surface holding the keyboard, if any */
	struct wl_listener new_output, new_xdg_surface, new_input, new_x11_surface, x11_ready;
	void *blood;
	/* xkb settings from the Blood config; empty layout means system default */
	char kb_layout[32], kb_variant[32], kb_options[96];
	int32_t kb_rate, kb_delay;
	struct wl_event_source *sig_hup, *sig_usr2, *sig_chld, *sig_term, *sig_int;
};

struct hb_view {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_xdg_surface *xdg;
	struct wlr_xwayland_surface *x11;   /* set for X11 windows, NULL for xdg */
	struct wlr_surface *x11_surface;    /* surface our scene node was made for */
	struct wlr_scene_node *node;
	struct wlr_scene_tree *deco;        /* focus border, drawn just under the surface */
	struct wlr_scene_rect *border;
	int32_t x, y, w, h;                 /* box Blood asked for (X11 configure) */
	int mapped, fullscreen;             /* fullscreen windows draw no border */
	struct wl_listener map, unmap, destroy, request_move, request_resize;
	struct wl_listener request_configure; /* X11 only */
	struct wl_listener request_maximize;  /* xdg only */
};

/* An override-redirect X11 window (menus, tooltips, popups of X11 apps). It is
 * positioned in root coordinates by Xwayland itself, so it gets a scene node at
 * its X position and is not tiled or focused by Blood. */
struct hb_x11_or {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_xwayland_surface *xs;
	struct wlr_scene_node *node;
	struct wlr_surface *surf;
	struct wl_listener map, set_geometry, destroy;
};

struct hb_output {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_output *wlr;
	struct wl_listener frame;
	struct wl_listener destroy;
};

struct hb_kb {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_input_device *device;
	struct wl_listener modifiers, key, destroy;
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

/* must match PopupInfo in hyprblood/popups.blood (hb_popup_read fills this) */
struct hb_popup_info {
	int32_t ax, ay, aw, ah;
	uint32_t anchor, gravity;
	int32_t size_w, size_h, off_x, off_y;
	uint32_t adjustment, grabbed, parent_kind, _pad;
	uint64_t parent;
};

/* One tracked xdg popup (a bar menu, tooltip, ...). `positioner` is the
 * client's current positioner: copied from the popup at creation and replaced
 * on every xdg_popup.reposition. Blood decides the geometry (popup_place). */
struct hb_popup {
	struct wl_list link;
	struct hb_hub *hub;
	struct wlr_xdg_surface *xs;
	struct wlr_scene_node *node;
	struct wlr_xdg_positioner positioner;
	uint32_t parent_kind; /* PARENT_VIEW=1 / PARENT_LAYER=2 (popups.blood) */
	uint64_t parent;      /* layer or view handle */
	int dismissed;
	struct wl_listener destroy;
};

static inline uint64_t up(void *p) { return (uint64_t)(uintptr_t)p; }

static void hb_popup_attach(struct hb_hub *hub, struct wlr_xdg_surface *xs,
	struct wlr_scene_node *parent_node, uint32_t parent_kind, uint64_t parent);
static inline void *as(uint64_t v) { return (void *)(uintptr_t)v; }

/* ── default look ──────────────────────────────────────────────────────── */

/* The built-in look: a near-black backdrop, a 2 px crimson border around the
 * focused window and a quiet grey one around the others. Hyprblood draws no
 * title bars, so clients are told to use server-side decorations and keep
 * their own mismatched ones off the screen (xdg-decoration). */
#define HB_BORDER 2
static const float HB_BG_COLOR[4] = { 0.039f, 0.039f, 0.051f, 1.0f };      /* #0a0a0d */
static const float HB_BORDER_FOCUS[4] = { 0.863f, 0.149f, 0.149f, 1.0f };   /* #dc2626 */
static const float HB_BORDER_IDLE[4] = { 0.184f, 0.184f, 0.208f, 1.0f };    /* #2f2f35 */

/* ── views ─────────────────────────────────────────────────────────────── */

/* the wlr_surface a view is drawn through, whichever protocol created it */
static struct wlr_surface *view_surface(struct hb_view *v) {
	if (v->xdg) return v->xdg->surface;
	if (v->x11) return v->x11->surface;
	return NULL;
}

/* One outer rectangle per view: bigger than the window by the border width and
 * drawn underneath it, so only the rim shows. It follows every position and
 * size change, hides while the view is unmapped, parked or fullscreen, and
 * takes the focus colour while the view is the focused one. */
static void view_deco_sync(struct hb_view *v) {
	if (!v->deco || !v->border) return;
	int on = v->mapped && !v->fullscreen && v->w > 0 && v->h > 0;
	wlr_scene_node_set_enabled(&v->deco->node, on);
	if (!on) return;
	wlr_scene_rect_set_size(v->border, v->w + 2 * HB_BORDER, v->h + 2 * HB_BORDER);
	wlr_scene_node_set_position(&v->deco->node, v->x - HB_BORDER, v->y - HB_BORDER);
	wlr_scene_rect_set_color(v->border,
		v->hub->focused == v ? HB_BORDER_FOCUS : HB_BORDER_IDLE);
}

/* the border tree is created before the surface node, so the window draws on
 * top of it; focus raises both, border first */
static void view_deco_create(struct hb_view *v) {
	v->deco = wlr_scene_tree_create(&v->hub->window_tree->node);
	if (!v->deco) return;
	v->border = wlr_scene_rect_create(&v->deco->node, 1, 1, HB_BORDER_IDLE);
	if (!v->border) {
		wlr_scene_node_destroy(&v->deco->node);
		v->deco = NULL;
		return;
	}
	wlr_scene_node_set_enabled(&v->deco->node, false);
}

/* X11 windows learn their box through ConfigureNotify; xdg through set_size */
static void x11_configure(struct hb_view *v) {
	if (!v->x11) return;
	int32_t w = v->w > 0 ? v->w : (int32_t)v->x11->width;
	int32_t h = v->h > 0 ? v->h : (int32_t)v->x11->height;
	if (w <= 0) w = 1;
	if (h <= 0) h = 1;
	wlr_xwayland_surface_configure(v->x11, (int16_t)v->x, (int16_t)v->y,
		(uint16_t)w, (uint16_t)h);
}

static void view_map(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_view *v = wl_container_of(l, v, map);
	v->mapped = 1;
	if (v->x11 && v->x11->surface && v->x11->surface != v->x11_surface) {
		/* the wl_surface of an X11 window only exists once it maps; the old node
		 * (if any) was destroyed together with its surface */
		struct wlr_scene_surface *ss = wlr_scene_surface_create(
			&v->hub->window_tree->node, v->x11->surface);
		if (ss) {
			v->node = &ss->node;
			v->node->data = v;
			v->x11_surface = v->x11->surface;
			wlr_scene_node_set_position(v->node, v->x, v->y);
		}
	}
	if (v->hub->blood) hb_blood_view_map(v->hub->blood, up(v));
	/* a client that asked to start maximized did so before it had a slot */
	if (v->xdg && v->xdg->toplevel && v->xdg->toplevel->requested.maximized &&
			v->hub->blood) hb_blood_request_maximize(v->hub->blood, up(v), 1);
	if (v->x11 && v->x11->maximized_vert && v->x11->maximized_horz &&
			v->hub->blood) hb_blood_request_maximize(v->hub->blood, up(v), 1);
	view_deco_sync(v);
}

static void view_unmap(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_view *v = wl_container_of(l, v, unmap);
	v->mapped = 0;
	if (v->hub->focused == v) v->hub->focused = NULL;
	view_deco_sync(v);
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
	wl_list_remove(&v->request_maximize.link);
	if (v->x11) wl_list_remove(&v->request_configure.link);
	wl_list_remove(&v->link);
	if (hub->focused == v) hub->focused = NULL;
	if (v->deco) wlr_scene_node_destroy(&v->deco->node);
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
	(void)ev;
}

/* X11 clients may ask to be moved or resized themselves; the compositor answers
 * with the box Blood assigned the view, so tiling stays authoritative. */
/* xdg_toplevel.set_maximized from the client: Blood decides what maximized means */
static void view_request_maximize(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_view *v = wl_container_of(l, v, request_maximize);
	int on = 0;
	if (v->xdg) on = (v->xdg->toplevel && v->xdg->toplevel->requested.maximized) ? 1 : 0;
	else if (v->x11) on = (v->x11->maximized_vert && v->x11->maximized_horz) ? 1 : 0;
	else return;
	if (v->hub->blood) hb_blood_request_maximize(v->hub->blood, up(v), (uint32_t)on);
}

static void view_request_configure(struct wl_listener *l, void *data) {
	struct hb_view *v = wl_container_of(l, v, request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	if (!v->x11) return;
	if (v->w <= 0 && ev->width > 0) v->w = ev->width;
	if (v->h <= 0 && ev->height > 0) v->h = ev->height;
	x11_configure(v);
}

static void handle_new_xdg_surface(struct wl_listener *l, void *data) {
	struct hb_hub *hub = wl_container_of(l, hub, new_xdg_surface);
	struct wlr_xdg_surface *xs = data;
	if (xs->role == WLR_XDG_SURFACE_ROLE_POPUP) {
		/* a popup belongs to a view (menus, tooltips) or to a layer surface (bar
		 * menus). new_surface fires on the popup's first commit, after
		 * zwlr_layer_surface_v1.get_popup has attached it to its parent, so the
		 * scene graph can place the popup node at popup->geometry relative to the
		 * parent node and the positioner is known. hb_popup_attach creates that
		 * node, tracks the popup and hands its raw positioner to Blood. */
		struct wlr_surface *ps = xs->popup->parent;
		if (!ps) return;
		if (wlr_surface_is_layer_surface(ps)) {
			struct wlr_layer_surface_v1 *plr = wlr_layer_surface_v1_from_wlr_surface(ps);
			struct hb_layer *pl = plr ? plr->data : NULL;
			if (pl && pl->node) hb_popup_attach(hub, xs, pl->node, 2, up(pl));
		} else if (wlr_surface_is_xdg_surface(ps)) {
			struct wlr_xdg_surface *parent = wlr_xdg_surface_from_wlr_surface(ps);
			if (parent && parent->data) {
				struct hb_view *v = NULL;
				uint64_t ph = 0;
				if (parent->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
					/* parent->data is the view's scene node, whose data is the view */
					struct wlr_scene_node *pn = parent->data;
					if (pn && pn->data) { v = pn->data; ph = up(v); }
				}
				if (v) hb_popup_attach(hub, xs, parent->data, 1, ph);
				else if (parent->data) hb_popup_attach(hub, xs, parent->data, 0, 0);
			}
		}
		return;
	}
	if (xs->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL) return;
	struct hb_view *v = calloc(1, sizeof(*v));
	if (!v) return;
	v->hub = hub;
	v->xdg = xs;
	view_deco_create(v);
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
	v->request_maximize.notify = view_request_maximize;
	wl_signal_add(&xs->toplevel->events.request_maximize, &v->request_maximize);
	wl_list_insert(&hub->views, &v->link);
}

/* ── XWayland ──────────────────────────────────────────────────────────── */

static void x11_or_map(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_x11_or *o = wl_container_of(l, o, map);
	struct wlr_surface *s = o->xs->surface;
	if (!s) return;
	if (!o->node || o->surf != s) {
		struct wlr_scene_surface *ss = wlr_scene_surface_create(
			&o->hub->window_tree->node, s);
		if (!ss) return;
		o->node = &ss->node;
		o->surf = s;
	}
	wlr_scene_node_set_position(o->node, o->xs->x, o->xs->y);
	wlr_scene_node_raise_to_top(o->node);
}

static void x11_or_set_geometry(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_x11_or *o = wl_container_of(l, o, set_geometry);
	if (o->node) wlr_scene_node_set_position(o->node, o->xs->x, o->xs->y);
}

static void x11_or_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_x11_or *o = wl_container_of(l, o, destroy);
	wl_list_remove(&o->map.link);
	wl_list_remove(&o->set_geometry.link);
	wl_list_remove(&o->destroy.link);
	wl_list_remove(&o->link);
	free(o);
}

static void handle_new_x11_surface(struct wl_listener *l, void *data) {
	struct hb_hub *hub = wl_container_of(l, hub, new_x11_surface);
	struct wlr_xwayland_surface *xs = data;
	if (xs->override_redirect) {
		struct hb_x11_or *o = calloc(1, sizeof(*o));
		if (!o) return;
		o->hub = hub;
		o->xs = xs;
		o->map.notify = x11_or_map;
		wl_signal_add(&xs->events.map, &o->map);
		o->set_geometry.notify = x11_or_set_geometry;
		wl_signal_add(&xs->events.set_geometry, &o->set_geometry);
		o->destroy.notify = x11_or_destroy;
		wl_signal_add(&xs->events.destroy, &o->destroy);
		wl_list_insert(&hub->x11_or, &o->link);
		return;
	}
	struct hb_view *v = calloc(1, sizeof(*v));
	if (!v) return;
	v->hub = hub;
	v->x11 = xs;
	v->x = xs->x;
	v->y = xs->y;
	v->w = xs->width;
	v->h = xs->height;
	view_deco_create(v);
	xs->data = v;
	/* at new_surface time the wl_surface does not exist yet; the scene node is
	 * created when the window maps and its first buffer is committed */
	v->map.notify = view_map; wl_signal_add(&xs->events.map, &v->map);
	v->unmap.notify = view_unmap; wl_signal_add(&xs->events.unmap, &v->unmap);
	v->destroy.notify = view_destroy; wl_signal_add(&xs->events.destroy, &v->destroy);
	v->request_move.notify = view_request_move;
	wl_signal_add(&xs->events.request_move, &v->request_move);
	v->request_resize.notify = view_request_resize;
	wl_signal_add(&xs->events.request_resize, &v->request_resize);
	v->request_configure.notify = view_request_configure;
	wl_signal_add(&xs->events.request_configure, &v->request_configure);
	v->request_maximize.notify = view_request_maximize;
	wl_signal_add(&xs->events.request_maximize, &v->request_maximize);
	wl_list_insert(&hub->views, &v->link);
}

static void handle_x11_ready(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_hub *hub = wl_container_of(l, hub, x11_ready);
	fprintf(stderr, "hyprblood: xwayland ready on DISPLAY=%s\n",
		hub->xwayland->display_name ? hub->xwayland->display_name : "?");
	fflush(stderr);
}

int32_t hb_view_set_position(uint64_t view, int32_t x, int32_t y) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	v->x = x;
	v->y = y;
	if (v->node) wlr_scene_node_set_position(v->node, x, y);
	view_deco_sync(v);
	x11_configure(v);
	return 0;
}

int32_t hb_view_set_size(uint64_t view, int32_t w, int32_t h) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	v->w = w;
	v->h = h;
	view_deco_sync(v);
	if (v->xdg) wlr_xdg_toplevel_set_size(v->xdg, w, h);
	else x11_configure(v);
	return 0;
}

int32_t hb_view_set_floating_size(uint64_t view, int32_t w, int32_t h) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	v->w = w;
	v->h = h;
	view_deco_sync(v);
	if (v->xdg) wlr_xdg_toplevel_set_size(v->xdg, w, h);
	else x11_configure(v);
	return 0;
}

int32_t hb_view_set_fullscreen(uint64_t view, int32_t on) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	v->fullscreen = on != 0;
	view_deco_sync(v);
	if (v->xdg) wlr_xdg_toplevel_set_fullscreen(v->xdg, on != 0);
	else if (v->x11) wlr_xwayland_surface_set_fullscreen(v->x11, on != 0);
	return 0;
}

int32_t hb_view_set_activated(uint64_t view, int32_t on) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	if (v->xdg) wlr_xdg_toplevel_set_activated(v->xdg, on != 0);
	else if (v->x11) wlr_xwayland_surface_activate(v->x11, on != 0);
	return 0;
}

int32_t hb_view_set_maximized(uint64_t view, int32_t on) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	if (v->xdg) wlr_xdg_toplevel_set_maximized(v->xdg, on != 0);
	else if (v->x11) wlr_xwayland_surface_set_maximized(v->x11, on != 0);
	return 0;
}

int32_t hb_view_close(uint64_t view) {
	struct hb_view *v = as(view);
	if (!v) return -1;
	if (v->xdg) wlr_xdg_toplevel_send_close(v->xdg);
	else if (v->x11) wlr_xwayland_surface_close(v->x11);
	return 0;
}

/* geometry = x, y, width, height as an out array of 4 int32s */
int32_t hb_view_geometry(uint64_t view, int32_t *out) {
	struct hb_view *v = as(view);
	if (!v || !out) return -1;
	if (v->x11) {
		out[0] = v->x; out[1] = v->y; out[2] = v->w; out[3] = v->h;
		return 0;
	}
	struct wlr_box box = {0};
	wlr_xdg_surface_get_geometry(v->xdg, &box);
	out[0] = box.x; out[1] = box.y; out[2] = box.width; out[3] = box.height;
	return 0;
}

int32_t hb_view_title(uint64_t view, char *buf, size_t len) {
	struct hb_view *v = as(view);
	if (!v || !buf || len == 0) return 0;
	const char *t = v->xdg ? (v->xdg->toplevel->title ? v->xdg->toplevel->title : "")
		: (v->x11 && v->x11->title ? v->x11->title : "");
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
	struct hb_view *old = hub->focused;
	if (old) {
		if (old->xdg) wlr_xdg_toplevel_set_activated(old->xdg, false);
		else if (old->x11) wlr_xwayland_surface_activate(old->x11, false);
	}
	hub->focused = v;
	hub->kb_layer = NULL;
	if (old) view_deco_sync(old);
	if (!v) {
		wlr_seat_keyboard_notify_clear_focus(hub->seat);
		return 0;
	}
	struct wlr_surface *surf = view_surface(v);
	if (v->deco) wlr_scene_node_raise_to_top(&v->deco->node);
	if (v->node) wlr_scene_node_raise_to_top(v->node);
	view_deco_sync(v);
	if (v->xdg) wlr_xdg_toplevel_set_activated(v->xdg, true);
	else if (v->x11) wlr_xwayland_surface_activate(v->x11, true);
	if (!surf) {
		wlr_seat_keyboard_notify_clear_focus(hub->seat);
		return 0;
	}
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(hub->seat);
	if (kb) {
		wlr_seat_keyboard_notify_enter(hub->seat, surf,
			kb->keycodes, kb->num_keycodes, &kb->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(hub->seat, surf, NULL, 0, NULL);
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
	wlr_seat_pointer_notify_button(hub->seat, time, button, (enum wlr_button_state)state);
}

void hb_pointer_axis(uint64_t hub_, uint32_t time, uint32_t orientation, double delta,
                     int32_t delta_discrete, uint32_t source) {
	struct hb_hub *hub = as(hub_);
	wlr_seat_pointer_notify_axis(hub->seat, time, (enum wlr_axis_orientation)orientation, delta,
		delta_discrete, (enum wlr_axis_source)source);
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
		(enum wlr_button_state)ev->state);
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

/* The dark backdrop covers the whole layout, so it has to be re-measured
 * whenever the set of outputs changes. */
static void fit_backdrop(struct hb_hub *hub) {
	struct wlr_box *obox = wlr_output_layout_get_box(hub->layout, NULL);
	if (hub->bg && obox && obox->width > 0 && obox->height > 0) {
		wlr_scene_rect_set_size(hub->bg, obox->width, obox->height);
		wlr_scene_node_set_position(&hub->bg->node, obox->x, obox->y);
		wlr_scene_node_set_enabled(&hub->bg->node, true);
	}
}

/* An output can go away at any time — a monitor is unplugged, a laptop lid
 * closes, a nested window is resized away. wlroots 0.15's output layout does
 * not drop destroyed outputs by itself, and neither does the scene, so the
 * layout would keep a dangling wlr_output and the frame listener would keep
 * touching freed memory. Removing the output from the layout is what tells the
 * scene adapter to destroy its scene output; then the bookkeeping goes. */
static void handle_output_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_output *o = wl_container_of(l, o, destroy);
	struct hb_hub *hub = o->hub;
	wl_list_remove(&o->frame.link);
	wl_list_remove(&o->destroy.link);
	wl_list_remove(&o->link);
	wlr_output_layout_remove(hub->layout, o->wlr);
	free(o);
	fit_backdrop(hub);
	/* Blood tracks a single output box: hand it the one that is left so the
	 * windows are re-tiled into the area that still exists. */
	if (hub->blood && !wl_list_empty(&hub->outputs)) {
		struct hb_output *next = wl_container_of(hub->outputs.next, next, link);
		hb_blood_output(hub->blood, up(next));
	}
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
	o->destroy.notify = handle_output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &o->destroy);
	wl_list_insert(&hub->outputs, &o->link);
	wlr_output_layout_add_auto(hub->layout, wlr_output);
	fit_backdrop(hub);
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
	/* bindings are configurable now, so any real modifier (not just Alt/Logo)
	 * may be part of one; mods == 0 (plain typing) never reaches Blood */
	if (hub->blood && nsyms > 0 &&
	    (mods & (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)) &&
	    ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		/* pass the XKB keysym: layout-independent, and works for virtual keyboards */
		handled = hb_blood_key(hub->blood, up(kb->device), (uint32_t)syms[0], ev->state,
		                       ev->time_msec, mods);
	}
	if (handled) return;
	wlr_seat_set_keyboard(hub->seat, kb->device);
	wlr_seat_keyboard_notify_key(hub->seat, ev->time_msec, ev->keycode, ev->state);
}

/* Compile the keymap described by the hub's kb_* settings (layout, variant,
 * options) and apply it plus the repeat rate/delay to one keyboard. Empty
 * layout means the system default keymap. A bad layout keeps the current
 * keymap and is logged. */
static void apply_keyboard_settings(struct hb_hub *hub, struct wlr_keyboard *kb) {
	if (!kb) return;
	struct xkb_context *xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!xctx) return;
	struct xkb_rule_names names = {
		.rules = NULL,
		.model = NULL,
		.layout = hub->kb_layout[0] ? hub->kb_layout : NULL,
		.variant = hub->kb_variant[0] ? hub->kb_variant : NULL,
		.options = hub->kb_options[0] ? hub->kb_options : NULL,
	};
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(xctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (keymap) {
		wlr_keyboard_set_keymap(kb, keymap);
		xkb_keymap_unref(keymap);
	} else {
		fprintf(stderr, "hyprblood: could not compile keymap (layout=%s variant=%s options=%s); keeping the previous one\n",
			hub->kb_layout, hub->kb_variant, hub->kb_options);
	}
	xkb_context_unref(xctx);
	int32_t rate = hub->kb_rate > 0 ? hub->kb_rate : 25;
	int32_t delay = hub->kb_delay > 0 ? hub->kb_delay : 600;
	wlr_keyboard_set_repeat_info(kb, rate, delay);
}

static void copy_cfg_str(char *dst, size_t cap, const uint8_t *src, size_t len) {
	if (!dst || cap == 0) return;
	if (!src) len = 0;
	if (len > cap - 1) len = cap - 1;
	if (len) memcpy(dst, src, len);
	dst[len] = '\0';
}

/* Called from Blood (config.blood push_keyboard_config) at startup and on every
 * reload: store the xkb settings on the hub, then re-apply them to every open
 * keyboard. Keyboards opened later get them in setup_keyboard. */
int32_t hb_keyboard_config(uint64_t hub_, const uint8_t *layout, size_t layout_len,
		const uint8_t *variant, size_t variant_len, const uint8_t *options,
		size_t options_len, int32_t rate, int32_t delay) {
	struct hb_hub *hub = as(hub_);
	if (!hub) return 0;
	copy_cfg_str(hub->kb_layout, sizeof(hub->kb_layout), layout, layout_len);
	copy_cfg_str(hub->kb_variant, sizeof(hub->kb_variant), variant, variant_len);
	copy_cfg_str(hub->kb_options, sizeof(hub->kb_options), options, options_len);
	hub->kb_rate = rate;
	hub->kb_delay = delay;
	int32_t applied = 0;
	struct hb_kb *kb;
	wl_list_for_each(kb, &hub->keyboards, link) {
		apply_keyboard_settings(hub, kb->device->keyboard);
		applied++;
	}
	return applied;
}

/* A keyboard went away (e.g. a wtype virtual keyboard exited): unhook it so
 * config reloads never touch a freed device. */
static void on_kb_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_kb *kb = wl_container_of(l, kb, destroy);
	wl_list_remove(&kb->link);
	wl_list_remove(&kb->modifiers.link);
	wl_list_remove(&kb->key.link);
	wl_list_remove(&kb->destroy.link);
	kb->device = NULL;
	/* The small hb_kb record is left allocated: freeing it while wlroots is
	 * still tearing the device down double-freed memory on shutdown. */
}

static void setup_keyboard(struct hb_hub *hub, struct wlr_input_device *dev) {
	apply_keyboard_settings(hub, dev->keyboard);
	struct hb_kb *kb = calloc(1, sizeof(*kb));
	kb->hub = hub;
	kb->device = dev;
	kb->modifiers.notify = on_kb_modifiers;
	wl_signal_add(&dev->keyboard->events.modifiers, &kb->modifiers);
	kb->key.notify = on_kb_key;
	wl_signal_add(&dev->keyboard->events.key, &kb->key);
	kb->destroy.notify = on_kb_destroy;
	wl_signal_add(&dev->events.destroy, &kb->destroy);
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

/* ── xdg popups: placement, reposition, dismissal, grabs ────────────────── */

/* wlroots 0.15 stores a client's positioner in this private struct
 * (types/wlr_xdg_shell.h): the resource plus the attributes. We only read it
 * to pick up the new positioner handed to xdg_popup.reposition. */
struct hb_positioner_resource {
	struct wl_resource *resource;
	struct wlr_xdg_positioner attrs;
};

static const struct xdg_popup_interface hb_popup_impl;

static void hb_popup_grab_end(struct wlr_xdg_popup_grab *g) {
	struct wlr_xdg_popup *popup, *tmp;
	wl_list_for_each_safe(popup, tmp, &g->popups, grab_link) {
		xdg_popup_send_popup_done(popup->resource);
	}
	wlr_seat_pointer_end_grab(g->seat);
	wlr_seat_keyboard_end_grab(g->seat);
	wlr_seat_touch_end_grab(g->seat);
}

/* The grab request is handled here (not by wlroots' static implementation)
 * because every popup resource uses our vtable so the v3 reposition request
 * has a handler; this mirrors wlroots 0.15's popup grab. */
static void hb_pointer_grab_enter(struct wlr_seat_pointer_grab *grab,
		struct wlr_surface *surface, double sx, double sy) {
	struct wlr_xdg_popup_grab *g = grab->data;
	if (surface && wl_resource_get_client(surface->resource) == g->client) {
		wlr_seat_pointer_enter(grab->seat, surface, sx, sy);
	} else {
		wlr_seat_pointer_clear_focus(grab->seat);
	}
}

static void hb_pointer_grab_clear_focus(struct wlr_seat_pointer_grab *grab) {
	wlr_seat_pointer_clear_focus(grab->seat);
}

static void hb_pointer_grab_motion(struct wlr_seat_pointer_grab *grab,
		uint32_t time, double sx, double sy) {
	wlr_seat_pointer_send_motion(grab->seat, time, sx, sy);
}

static uint32_t hb_pointer_grab_button(struct wlr_seat_pointer_grab *grab,
		uint32_t time, uint32_t button, enum wlr_button_state state) {
	uint32_t serial = wlr_seat_pointer_send_button(grab->seat, time, button, state);
	if (serial) {
		return serial;
	}
	hb_popup_grab_end(grab->data);
	return 0;
}

static void hb_pointer_grab_axis(struct wlr_seat_pointer_grab *grab, uint32_t time,
		enum wlr_axis_orientation orientation, double value, int32_t value_discrete,
		enum wlr_axis_source source) {
	wlr_seat_pointer_send_axis(grab->seat, time, orientation, value, value_discrete, source);
}

static void hb_pointer_grab_frame(struct wlr_seat_pointer_grab *grab) {
	wlr_seat_pointer_send_frame(grab->seat);
}

static void hb_pointer_grab_cancel(struct wlr_seat_pointer_grab *grab) {
	hb_popup_grab_end(grab->data);
}

static const struct wlr_pointer_grab_interface hb_pointer_grab_impl = {
	.enter = hb_pointer_grab_enter,
	.clear_focus = hb_pointer_grab_clear_focus,
	.motion = hb_pointer_grab_motion,
	.button = hb_pointer_grab_button,
	.axis = hb_pointer_grab_axis,
	.frame = hb_pointer_grab_frame,
	.cancel = hb_pointer_grab_cancel,
};

static void hb_keyboard_grab_enter(struct wlr_seat_keyboard_grab *grab,
		struct wlr_surface *surface, uint32_t keycodes[], size_t num_keycodes,
		struct wlr_keyboard_modifiers *modifiers) {
	(void)grab; (void)surface; (void)keycodes; (void)num_keycodes; (void)modifiers;
}

static void hb_keyboard_grab_clear_focus(struct wlr_seat_keyboard_grab *grab) {
	(void)grab;
}

static void hb_keyboard_grab_key(struct wlr_seat_keyboard_grab *grab, uint32_t time,
		uint32_t key, uint32_t state) {
	wlr_seat_keyboard_send_key(grab->seat, time, key, state);
}

static void hb_keyboard_grab_modifiers(struct wlr_seat_keyboard_grab *grab,
		struct wlr_keyboard_modifiers *modifiers) {
	wlr_seat_keyboard_send_modifiers(grab->seat, modifiers);
}

static void hb_keyboard_grab_cancel(struct wlr_seat_keyboard_grab *grab) {
	wlr_seat_pointer_end_grab(grab->seat);
}

static const struct wlr_keyboard_grab_interface hb_keyboard_grab_impl = {
	.enter = hb_keyboard_grab_enter,
	.clear_focus = hb_keyboard_grab_clear_focus,
	.key = hb_keyboard_grab_key,
	.modifiers = hb_keyboard_grab_modifiers,
	.cancel = hb_keyboard_grab_cancel,
};

static uint32_t hb_touch_grab_down(struct wlr_seat_touch_grab *grab, uint32_t time,
		struct wlr_touch_point *point) {
	struct wlr_xdg_popup_grab *g = grab->data;
	if (wl_resource_get_client(point->surface->resource) != g->client) {
		hb_popup_grab_end(g);
		return 0;
	}
	return wlr_seat_touch_send_down(grab->seat, point->surface, time, point->touch_id,
		point->sx, point->sy);
}

static void hb_touch_grab_up(struct wlr_seat_touch_grab *grab, uint32_t time,
		struct wlr_touch_point *point) {
	wlr_seat_touch_send_up(grab->seat, time, point->touch_id);
}

static void hb_touch_grab_motion(struct wlr_seat_touch_grab *grab, uint32_t time,
		struct wlr_touch_point *point) {
	wlr_seat_touch_send_motion(grab->seat, time, point->touch_id, point->sx, point->sy);
}

static void hb_touch_grab_enter(struct wlr_seat_touch_grab *grab, uint32_t time,
		struct wlr_touch_point *point) {
	(void)grab; (void)time; (void)point;
}

static void hb_touch_grab_frame(struct wlr_seat_touch_grab *grab) {
	wlr_seat_touch_send_frame(grab->seat);
}

static void hb_touch_grab_cancel(struct wlr_seat_touch_grab *grab) {
	wlr_seat_touch_end_grab(grab->seat);
}

static const struct wlr_touch_grab_interface hb_touch_grab_impl = {
	.down = hb_touch_grab_down,
	.up = hb_touch_grab_up,
	.motion = hb_touch_grab_motion,
	.enter = hb_touch_grab_enter,
	.frame = hb_touch_grab_frame,
	.cancel = hb_touch_grab_cancel,
};

static void hb_popup_grab_seat_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct wlr_xdg_popup_grab *g = wl_container_of(listener, g, seat_destroy);
	wl_list_remove(&g->seat_destroy.link);
	struct wlr_xdg_popup *popup, *next;
	wl_list_for_each_safe(popup, next, &g->popups, grab_link) {
		wlr_xdg_popup_destroy(popup->base);
	}
	wl_list_remove(&g->link);
	free(g);
}

/* reuse the seat's popup grab (wlroots owns that list; its unmap path walks
 * popup->grab_link in the same struct), creating it on first use */
static struct wlr_xdg_popup_grab *hb_popup_grab_for(struct hb_hub *hub, struct wlr_seat *seat) {
	struct wlr_xdg_popup_grab *g;
	wl_list_for_each(g, &hub->xdg_shell->popup_grabs, link) {
		if (g->seat == seat) return g;
	}
	g = calloc(1, sizeof(*g));
	if (!g) return NULL;
	g->pointer_grab.data = g;
	g->pointer_grab.interface = &hb_pointer_grab_impl;
	g->keyboard_grab.data = g;
	g->keyboard_grab.interface = &hb_keyboard_grab_impl;
	g->touch_grab.data = g;
	g->touch_grab.interface = &hb_touch_grab_impl;
	wl_list_init(&g->popups);
	wl_list_insert(&hub->xdg_shell->popup_grabs, &g->link);
	g->seat = seat;
	g->seat_destroy.notify = hb_popup_grab_seat_destroy;
	wl_signal_add(&seat->events.destroy, &g->seat_destroy);
	return g;
}

static void hb_popup_handle_grab(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *seat_resource, uint32_t serial) {
	(void)client; (void)serial;
	struct hb_popup *hp = wl_resource_get_user_data(resource);
	struct wlr_seat_client *seat_client = wlr_seat_client_from_resource(seat_resource);
	if (!hp || !hp->xs || !hp->xs->popup || !seat_client) return;
	struct wlr_xdg_surface *surface = hp->xs;
	if (surface->popup->committed) {
		wl_resource_post_error(surface->popup->resource, XDG_POPUP_ERROR_INVALID_GRAB,
			"xdg_popup is already mapped");
		return;
	}
	struct wlr_xdg_popup_grab *g = hb_popup_grab_for(hp->hub, seat_client->seat);
	if (!g) return;
	if (!wl_list_empty(&surface->popups)) {
		wl_resource_post_error(surface->client->resource, XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP,
			"xdg_popup was not created on the topmost popup");
		return;
	}
	g->client = surface->client->client;
	surface->popup->seat = seat_client->seat;
	wl_list_insert(&g->popups, &surface->popup->grab_link);
	wlr_seat_pointer_start_grab(seat_client->seat, &g->pointer_grab);
	wlr_seat_keyboard_start_grab(seat_client->seat, &g->keyboard_grab);
	wlr_seat_touch_start_grab(seat_client->seat, &g->touch_grab);
}

static void hb_popup_handle_destroy(struct wl_client *client, struct wl_resource *resource) {
	(void)client;
	struct hb_popup *hp = wl_resource_get_user_data(resource);
	if (hp && hp->xs && !wl_list_empty(&hp->xs->popups)) {
		wl_resource_post_error(hp->xs->client->resource, XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP,
			"xdg_popup was destroyed while it was not the topmost popup");
		return;
	}
	wl_resource_destroy(resource);
}

/* xdg_popup.reposition (xdg-shell v3): the client hands us a fresh positioner;
 * Blood re-runs the placement policy and answers with repositioned + configure. */
static void hb_popup_handle_reposition(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *positioner_resource, uint32_t token) {
	(void)client;
	struct hb_popup *hp = wl_resource_get_user_data(resource);
	if (!hp || !hp->xs || !hp->xs->popup) return;
	struct hb_positioner_resource *pr = wl_resource_get_user_data(positioner_resource);
	if (!pr) return;
	hp->positioner = pr->attrs;
	if (hp->hub->blood) hb_blood_popup_reposition(hp->hub->blood, up(hp), token);
}

static void hb_popup_resource_destroy(struct wl_resource *resource) {
	struct hb_popup *hp = wl_resource_get_user_data(resource);
	if (hp && hp->xs) wlr_xdg_popup_destroy(hp->xs);
}

static const struct xdg_popup_interface hb_popup_impl = {
	.destroy = hb_popup_handle_destroy,
	.grab = hb_popup_handle_grab,
	.reposition = hb_popup_handle_reposition,
};

static void hb_popup_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_popup *hp = wl_container_of(l, hp, destroy);
	struct hb_hub *hub = hp->hub;
	wl_list_remove(&hp->destroy.link);
	wl_list_remove(&hp->link);
	uint64_t id = up(hp);
	hp->xs = NULL;
	hp->node = NULL;
	free(hp);
	if (hub->blood) hb_blood_popup_destroy(hub->blood, id);
}

static void hb_popup_attach(struct hb_hub *hub, struct wlr_xdg_surface *xs,
		struct wlr_scene_node *parent_node, uint32_t parent_kind, uint64_t parent) {
	if (!hub || !xs || !xs->popup || !parent_node) return;
	struct wlr_scene_node *node = wlr_scene_xdg_surface_create(parent_node, xs);
	if (!node) return;
	xs->data = node;
	struct hb_popup *hp = calloc(1, sizeof(*hp));
	if (!hp) return;
	hp->hub = hub;
	hp->xs = xs;
	hp->node = node;
	hp->positioner = xs->popup->positioner;
	hp->parent_kind = parent_kind;
	hp->parent = parent;
	hp->destroy.notify = hb_popup_destroy;
	wl_signal_add(&xs->events.destroy, &hp->destroy);
	wl_list_insert(&hub->popups, &hp->link);
	/* our vtable handles reposition (v3) and the popup grab; user_data is the
	 * tracked popup instead of wlroots' xdg_surface */
	wl_resource_set_implementation(xs->popup->resource, &hb_popup_impl, hp,
		hb_popup_resource_destroy);
	if (hub->blood) hb_blood_popup_new(hub->blood, up(hp));
}

/* Blood reads the popup's current positioner and parent (hb_popup_read) */
int32_t hb_popup_read(uint64_t popup, struct hb_popup_info *out) {
	struct hb_popup *hp = as(popup);
	if (!hp || !hp->xs || !hp->xs->popup || !out) return -1;
	struct wlr_xdg_positioner *p = &hp->positioner;
	out->ax = p->anchor_rect.x;
	out->ay = p->anchor_rect.y;
	out->aw = p->anchor_rect.width;
	out->ah = p->anchor_rect.height;
	out->anchor = (uint32_t)p->anchor;
	out->gravity = (uint32_t)p->gravity;
	out->size_w = p->size.width;
	out->size_h = p->size.height;
	out->off_x = p->offset.x;
	out->off_y = p->offset.y;
	out->adjustment = p->constraint_adjustment;
	out->grabbed = hp->xs->popup->seat != NULL ? 1 : 0;
	out->parent_kind = hp->parent_kind;
	out->parent = hp->parent;
	out->_pad = 0;
	return 0;
}

/* Blood decided the popup's geometry relative to its parent: apply it and send
 * a configure (wlroots' scene moves the popup node on the next commit too) */
int32_t hb_popup_place(uint64_t popup, int32_t x, int32_t y, int32_t w, int32_t h) {
	struct hb_popup *hp = as(popup);
	if (!hp || !hp->xs || !hp->xs->popup) return -1;
	struct wlr_xdg_popup *p = hp->xs->popup;
	p->geometry.x = x;
	p->geometry.y = y;
	p->geometry.width = w < 1 ? 1 : w;
	p->geometry.height = h < 1 ? 1 : h;
	if (hp->node) wlr_scene_node_set_position(hp->node, p->geometry.x, p->geometry.y);
	if (hp->xs->configured) wlr_xdg_surface_schedule_configure(hp->xs);
	return 0;
}

/* Tell the client a reposition request with `token` is done (xdg-shell v3) */
int32_t hb_popup_repositioned(uint64_t popup, uint32_t token) {
	struct hb_popup *hp = as(popup);
	if (!hp || !hp->xs || !hp->xs->popup || !hp->xs->popup->resource) return -1;
	if (wl_resource_get_version(hp->xs->popup->resource) >= XDG_POPUP_REPOSITIONED_SINCE_VERSION) {
		xdg_popup_send_repositioned(hp->xs->popup->resource, token);
	}
	return 0;
}

/* Blood decided an outside click dismisses this (non-grabbing) popup: send the
 * protocol's popup_done. The client destroys its popup in response, which comes
 * back through hb_popup_destroy. */
int32_t hb_popup_dismiss(uint64_t popup) {
	struct hb_popup *hp = as(popup);
	if (!hp || !hp->xs || !hp->xs->popup || !hp->xs->popup->resource) return -1;
	if (!hp->dismissed) {
		hp->dismissed = 1;
		xdg_popup_send_popup_done(hp->xs->popup->resource);
	}
	return 0;
}

/* ── xdg-decoration ────────────────────────────────────────────────────── */

/* One decoration object per toplevel. Hyprblood answers SERVER_SIDE: it draws
 * the focus border itself and no title bar, so clients such as foot drop their
 * own toolkit-coloured client-side title bar. */
struct hb_deco {
	struct wl_listener request_mode, destroy;
	struct wlr_xdg_toplevel_decoration_v1 *deco;
};

static void deco_request_mode(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_deco *d = wl_container_of(l, d, request_mode);
	wlr_xdg_toplevel_decoration_v1_set_mode(d->deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void deco_destroy(struct wl_listener *l, void *data) {
	(void)data;
	struct hb_deco *d = wl_container_of(l, d, destroy);
	wl_list_remove(&d->request_mode.link);
	wl_list_remove(&d->destroy.link);
	free(d);
}

static void on_new_toplevel_decoration(struct wl_listener *l, void *data) {
	(void)l;
	struct wlr_xdg_toplevel_decoration_v1 *deco = data;
	struct hb_deco *d = calloc(1, sizeof(*d));
	if (!d) return;
	d->deco = deco;
	d->request_mode.notify = deco_request_mode;
	wl_signal_add(&deco->events.request_mode, &d->request_mode);
	d->destroy.notify = deco_destroy;
	wl_signal_add(&deco->events.destroy, &d->destroy);
	wlr_xdg_toplevel_decoration_v1_set_mode(deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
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

/* ── child processes and reload signals ─────────────────────────────────── */

/* Pids spawned by hb_spawn/hb_spawn_bytes. Only these are reaped by our
 * SIGCHLD handler: Xwayland is started by wlroots, which waits for its own
 * child, so reaping with waitpid(-1, ...) would steal that exit status. */
#define HB_MAX_KIDS 128
static pid_t hb_kids[HB_MAX_KIDS];
static int hb_nkids = 0;

static void hb_track_child(pid_t pid) {
	if (pid <= 0) return;
	if (hb_nkids < HB_MAX_KIDS) {
		hb_kids[hb_nkids++] = pid;
	}
}

static void hb_reap_children(void) {
	int i = 0;
	while (i < hb_nkids) {
		pid_t pid = hb_kids[i];
		int status = 0;
		pid_t r = waitpid(pid, &status, WNOHANG);
		if (r == 0) {
			i++;
		} else {
			/* reaped (r == pid) or no longer our child (r < 0): drop the entry */
			hb_kids[i] = hb_kids[--hb_nkids];
		}
	}
}

/* SIGTERM and SIGINT leave through the same door as SUPER+Esc: the event loop
 * stops, Blood's shutdown runs and the clients are disconnected cleanly instead
 * of being left to discover a dead socket. `kill`, systemctl and a Ctrl-C in the
 * launching terminal all send these. */
static int on_signal_quit(int signal, void *data) {
	(void)signal;
	struct hb_hub *hub = data;
	if (hub && hub->display) wl_display_terminate(hub->display);
	return 0;
}

static int on_signal_reload(int signal, void *data) {
	struct hb_hub *hub = data;
	if (hub && hub->blood) {
		hb_blood_reload(hub->blood, (uint32_t)signal);
	}
	return 0;
}

static int on_signal_child(int signal, void *data) {
	(void)signal;
	(void)data;
	hb_reap_children();
	return 0;
}

uint64_t hb_create(void) {
	wlr_log_init(WLR_INFO, NULL);
	struct hb_hub *hub = calloc(1, sizeof(*hub));
	if (!hub) return 0;
	wl_list_init(&hub->views);
	wl_list_init(&hub->outputs);
	wl_list_init(&hub->keyboards);
	wl_list_init(&hub->layers);
	wl_list_init(&hub->listeners);
	wl_list_init(&hub->popups);
	wl_list_init(&hub->x11_or);

	hub->display = wl_display_create();
	if (!hub->display) goto fail;
	hub->backend = wlr_backend_autocreate(hub->display);
	if (!hub->backend) goto fail;
	hub->renderer = wlr_renderer_autocreate(hub->backend);
	if (!hub->renderer) goto fail;
	wlr_renderer_init_wl_display(hub->renderer, hub->display);
	hub->allocator = wlr_allocator_autocreate(hub->backend, hub->renderer);
	if (!hub->allocator) goto fail;
	hub->compositor = wlr_compositor_create(hub->display, hub->renderer);
	wlr_data_device_manager_create(hub->display);
	wlr_screencopy_manager_v1_create(hub->display);
	hub->layout = wlr_output_layout_create();
	wlr_xdg_output_manager_v1_create(hub->display, hub->layout);
	hub->new_output.notify = handle_new_output;
	wl_signal_add(&hub->backend->events.new_output, &hub->new_output);
	hub->scene = wlr_scene_create();
	wlr_scene_attach_output_layout(hub->scene, hub->layout);
	/* back-to-front stacking: built-in backdrop, background layer, bottom, views,
	 * top, overlay. A wallpaper on the background layer covers the backdrop. */
	hub->bg = wlr_scene_rect_create(&hub->scene->node, 1, 1, HB_BG_COLOR);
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
	struct wlr_xdg_decoration_manager_v1 *deco_mgr = wlr_xdg_decoration_manager_v1_create(hub->display);
	if (deco_mgr) attach(hub, &deco_mgr->events.new_toplevel_decoration, on_new_toplevel_decoration, NULL);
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
	/* XWayland starts lazily on the first X11 client; failure is not fatal, the
	 * rest of the compositor keeps working without X11 apps */
	hub->xwayland = wlr_xwayland_create(hub->display, hub->compositor, true);
	if (hub->xwayland) {
		wlr_xwayland_set_seat(hub->xwayland, hub->seat);
		hub->new_x11_surface.notify = handle_new_x11_surface;
		wl_signal_add(&hub->xwayland->events.new_surface, &hub->new_x11_surface);
		hub->x11_ready.notify = handle_x11_ready;
		wl_signal_add(&hub->xwayland->events.ready, &hub->x11_ready);
	} else {
		fprintf(stderr, "hyprblood: XWayland could not be created, X11 apps will not run\n");
	}
	/* SIGHUP and SIGUSR2 reload the config through Blood; SIGCHLD reaps
	 * spawned commands so exec-once / spawn bindings leave no zombies */
	struct wl_event_loop *loop = wl_display_get_event_loop(hub->display);
	hub->sig_hup = wl_event_loop_add_signal(loop, SIGHUP, on_signal_reload, hub);
	hub->sig_usr2 = wl_event_loop_add_signal(loop, SIGUSR2, on_signal_reload, hub);
	hub->sig_chld = wl_event_loop_add_signal(loop, SIGCHLD, on_signal_child, hub);
	hub->sig_term = wl_event_loop_add_signal(loop, SIGTERM, on_signal_quit, hub);
	hub->sig_int = wl_event_loop_add_signal(loop, SIGINT, on_signal_quit, hub);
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

/* Directory holding the running binary, without the trailing slash, so the
 * session can find the files shipped next to it (`defaults/`). Returns an
 * empty string when /proc/self/exe cannot be read. */
const char *hb_exe_dir(void) {
	static char dir[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", dir, sizeof(dir) - 1);
	if (n <= 0) {
		dir[0] = '\0';
		return dir;
	}
	dir[n] = '\0';
	char *slash = strrchr(dir, '/');
	if (slash && slash != dir) *slash = '\0';
	else if (slash) slash[1] = '\0';
	else dir[0] = '\0';
	return dir;
}

/* Export HYPRBLOOD_DEFAULTS=<exe dir>/defaults so commands spawned by the
 * default keymap (the SUPER+D launcher) and exec-once children can find the
 * files shipped next to the binary. Returns 1 on success, 0 otherwise. */
int32_t hb_export_defaults(void) {
	const char *dir = hb_exe_dir();
	if (!dir || !dir[0]) return 0;
	char buf[PATH_MAX + 16];
	int n = snprintf(buf, sizeof(buf), "%s/defaults", dir);
	if (n <= 0 || (size_t)n >= sizeof(buf)) return 0;
	return setenv("HYPRBLOOD_DEFAULTS", buf, 1) == 0 ? 1 : 0;
}

/* Publish the focused workspace for bar modules (the default waybar theme
 * reads it): the number goes to $XDG_RUNTIME_DIR/hyprblood-ws, or
 * /tmp/hyprblood-ws when XDG_RUNTIME_DIR is unset. Written to a temporary
 * file and renamed so a reader never sees a half-written number. Failures
 * are ignored: the bar falls back to workspace 1. */
void hb_status_ws(uint32_t ws) {
	const char *rt = getenv("XDG_RUNTIME_DIR");
	if (!rt || !*rt) rt = "/tmp";
	char path[PATH_MAX], tmp[PATH_MAX];
	if (snprintf(path, sizeof(path), "%s/hyprblood-ws", rt) >= (int)sizeof(path)) return;
	if (snprintf(tmp, sizeof(tmp), "%s/hyprblood-ws.tmp", rt) >= (int)sizeof(tmp)) return;
	/* XDG_RUNTIME_DIR is unset on a plain TTY login, which drops this into
	 * world-writable /tmp. Following a symlink parked at the temp path let a local
	 * user point the status write at any file this user can write, so create it
	 * without following and retry once if something is in the way. */
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0 && errno == ELOOP) {
		unlink(tmp);
		fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	}
	if (fd < 0) return;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		return;
	}
	if (fprintf(f, "%u\n", (unsigned)ws) < 0 || fclose(f) != 0) {
		unlink(tmp);
		return;
	}
	rename(tmp, path);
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
	/* The process exits right after this call, so the kernel reclaims the
	 * display, clients and backend. Calling wl_display_destroy() here trips a
	 * double free inside wlroots 0.15 teardown (with signal sources and client
	 * keyboards attached), so leave the teardown to process exit. */
	/* wl_display_destroy() is also what unlinks the socket and its lock file,
	 * and skipping it left both behind on every exit: the next start then had to
	 * call itself wayland-1, and a client holding the old WAYLAND_DISPLAY found a
	 * socket nothing was listening on. */
	if (!hub->socket[0]) return;
	const char *rt = getenv("XDG_RUNTIME_DIR");
	if (!rt || !*rt) rt = "/tmp";
	char path[PATH_MAX];
	if (snprintf(path, sizeof(path), "%s/%s", rt, hub->socket) < (int)sizeof(path)) unlink(path);
	if (snprintf(path, sizeof(path), "%s/%s.lock", rt, hub->socket) < (int)sizeof(path)) unlink(path);
}

/* run a shell command detached (fork + sh -c), returns child pid or -1 */
int32_t hb_spawn(const char *cmd) {
	if (!cmd) return -1;
	pid_t pid = fork();
	if (pid == 0) {
		execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	hb_track_child(pid);
	return (int32_t)pid;
}

/* run a command from Blood ([u8] bytes, not NUL-terminated): copy, spawn, free */
int32_t hb_spawn_bytes(const uint8_t *cmd, size_t len) {
	if (!cmd || len == 0) return -1;
	char *c = malloc(len + 1);
	if (!c) return -1;
	memcpy(c, cmd, len);
	c[len] = '\0';
	int32_t pid = hb_spawn(c);
	free(c);
	return pid;
}

/* ── Lua configuration ───────────────────────────────────────────────────
 *
 * A `config.lua` is evaluated in a fresh Lua state and turned into the same
 * `key = value` text the plain config file uses, so Blood parses both with
 * the same code. The script sets globals (`gaps = 12`, `kb_layout = "us"`,
 * ...) and calls `bind(...)` / `exec_once(...)`, with full Lua around them
 * (variables, loops, conditionals, helper functions). Nothing is kept open
 * afterwards: the result is a plain config string that Blood owns via
 * hb_str_free. */

struct hb_lua_out {
	char *buf;
	size_t len, cap;
};

static void lua_out_line(struct hb_lua_out *o, const char *key, const char *val) {
	size_t kl = strlen(key), vl = strlen(val);
	if (o->len + kl + vl + 3 > o->cap) {
		size_t cap = o->cap ? o->cap : 512;
		while (cap < o->len + kl + vl + 3) cap *= 2;
		char *nb = realloc(o->buf, cap);
		if (!nb) return;
		o->buf = nb;
		o->cap = cap;
	}
	if (!o->buf) return;
	memcpy(o->buf + o->len, key, kl);
	o->len += kl;
	memcpy(o->buf + o->len, " = ", 3);
	o->len += 3;
	memcpy(o->buf + o->len, val, vl);
	o->len += vl;
	o->buf[o->len++] = '\n';
	o->buf[o->len] = '\0';
}

/* bind("SUPER, Return, spawn foot") or bind("SUPER", "Return", "spawn", "foot") */
static int l_bind(lua_State *L) {
	struct hb_lua_out *o = lua_touserdata(L, lua_upvalueindex(1));
	int n = lua_gettop(L);
	if (n == 1) {
		lua_out_line(o, "bind", luaL_checkstring(L, 1));
		return 0;
	}
	if (n != 3 && n != 4) {
		return luaL_error(L, "bind expects (line) or (mods, key, action[, arg])");
	}
	const char *mods = luaL_checkstring(L, 1);
	const char *key = luaL_checkstring(L, 2);
	const char *act = luaL_checkstring(L, 3);
	char buf[512];
	if (n == 4 && !lua_isnil(L, 4)) {
		const char *arg = lua_tostring(L, 4);
		if (!arg) return luaL_error(L, "bind: the argument must be a string or number");
		snprintf(buf, sizeof(buf), "%s, %s, %s %s", mods, key, act, arg);
	} else {
		snprintf(buf, sizeof(buf), "%s, %s, %s", mods, key, act);
	}
	lua_out_line(o, "bind", buf);
	return 0;
}

/* exec_once("foot -e htop") */
static int l_exec_once(lua_State *L) {
	struct hb_lua_out *o = lua_touserdata(L, lua_upvalueindex(1));
	if (lua_gettop(L) != 1) return luaL_error(L, "exec_once expects one command string");
	lua_out_line(o, "exec-once", luaL_checkstring(L, 1));
	return 0;
}

static void lua_global_string(lua_State *L, struct hb_lua_out *o, const char *name) {
	lua_getglobal(L, name);
	if (lua_type(L, -1) == LUA_TSTRING) {
		const char *v = lua_tostring(L, -1);
		if (v && *v) lua_out_line(o, name, v);
	}
	lua_pop(L, 1);
}

static void lua_global_int(lua_State *L, struct hb_lua_out *o, const char *name) {
	lua_getglobal(L, name);
	if (lua_isinteger(L, -1)) {
		char buf[32];
		snprintf(buf, sizeof(buf), "%lld", (long long)lua_tointeger(L, -1));
		lua_out_line(o, name, buf);
	}
	lua_pop(L, 1);
}

/* kb_repeat = { 40, 300 } or kb_repeat = "40 300" */
static void lua_global_repeat(lua_State *L, struct hb_lua_out *o) {
	lua_getglobal(L, "kb_repeat");
	if (lua_type(L, -1) == LUA_TSTRING) {
		lua_out_line(o, "kb_repeat", lua_tostring(L, -1));
	} else if (lua_istable(L, -1)) {
		lua_rawgeti(L, -1, 1);
		lua_rawgeti(L, -2, 2);
		if (lua_isinteger(L, -2) && lua_isinteger(L, -1)) {
			char buf[48];
			snprintf(buf, sizeof(buf), "%lld %lld", (long long)lua_tointeger(L, -2), (long long)lua_tointeger(L, -1));
			lua_out_line(o, "kb_repeat", buf);
		}
		lua_pop(L, 2);
	}
	lua_pop(L, 1);
}

/* Run `path` as Lua and return the generated config text (never NULL: an
 * empty string means the file is missing or failed, and an error is logged). */
static char *hb_lua_to_config(const char *path) {
	lua_State *L = luaL_newstate();
	if (!L) return strdup("");
	luaL_openlibs(L);
	struct hb_lua_out o = {0};
	lua_pushlightuserdata(L, &o);
	lua_pushcclosure(L, l_bind, 1);
	lua_setglobal(L, "bind");
	lua_pushlightuserdata(L, &o);
	lua_pushcclosure(L, l_exec_once, 1);
	lua_setglobal(L, "exec_once");

	int rc = luaL_loadfile(L, path);
	if (rc == LUA_OK) rc = lua_pcall(L, 0, 0, 0);
	if (rc != LUA_OK) {
		if (rc != LUA_ERRFILE) {
			const char *msg = lua_tostring(L, -1);
			char logbuf[512];
			snprintf(logbuf, sizeof(logbuf), "config.lua: %s", msg ? msg : "error");
			hb_log(logbuf);
		}
		lua_close(L);
		free(o.buf);
		return strdup("");
	}
	lua_global_int(L, &o, "gaps");
	lua_global_string(L, &o, "kb_layout");
	lua_global_string(L, &o, "kb_variant");
	lua_global_string(L, &o, "kb_options");
	lua_global_repeat(L, &o);
	lua_close(L);
	return o.buf ? o.buf : strdup("");
}

/* Blood entry points: [u8] path -> [u8]-backed C string (free with hb_str_free) */
const char *hb_lua_config(const uint8_t *path, size_t len) {
	if (!path || len == 0) return strdup("");
	char *p = malloc(len + 1);
	if (!p) return strdup("");
	memcpy(p, path, len);
	p[len] = '\0';
	char *out = hb_lua_to_config(p);
	free(p);
	return out;
}

void hb_str_free(const char *s) {
	free((void *)s);
}
