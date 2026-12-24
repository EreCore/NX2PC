/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2ui - see nx2ui.h. Included by the program's single source file.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "nx2ui.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/input-event-codes.h>

#include "protocol/xdg-shell-client.h"
#include "protocol/xdg-decoration-unstable-v1-client.h"
#include "protocol/wlr-layer-shell-unstable-v1-client.h"
#include "protocol/tablet-unstable-v2-client.h"
#include "protocol/cursor-shape-v1-client.h"
#include "protocol/input-method-unstable-v1-client.h"
#include "protocol/fake-input-client.h"
/* the generated interface tables (one translation unit, see nx2ui.h) */
#include "protocol/xdg-shell-protocol.c"
#include "protocol/xdg-decoration-unstable-v1-protocol.c"
#include "protocol/wlr-layer-shell-unstable-v1-protocol.c"
#include "protocol/tablet-unstable-v2-protocol.c"
#include "protocol/cursor-shape-v1-protocol.c"
#include "protocol/input-method-unstable-v1-protocol.c"
#include "protocol/fake-input-protocol.c"

#define NX2UI_MAX_WATCH 16
#define NX2UI_MAX_TIMER 32
#define NX2UI_MAX_TOUCH 8

struct nx2ui_buffer {
	struct wl_buffer *wl;
	void *data;
	size_t size;
	int w, h, busy;
	cairo_surface_t *cs;
};

struct nx2ui_surface {
	struct nx2ui *ui;
	enum nx2ui_kind kind;
	struct wl_surface *wl;
	struct xdg_surface *xdg;
	struct xdg_toplevel *top;
	struct zxdg_toplevel_decoration_v1 *deco;
	struct zwlr_layer_surface_v1 *layer;
	struct nx2ui_layer_spec spec;
	const struct nx2ui_handlers *hd;
	void *data;
	int w, h, pending_w, pending_h;
	int configured, dirty, damage_all;
	int dx0, dy0, dx1, dy1;
	int opaque;
	struct wl_callback *frame;
	struct nx2ui_buffer buf[2];
	struct nx2ui_surface *next;
};

struct nx2ui_watch_ent {
	int fd;
	short events;
	nx2ui_fd_cb cb;
	void *data;
};

struct nx2ui_timer_ent {
	int id;
	uint64_t due;
	nx2ui_timer_cb cb;
	void *data;
};

struct nx2ui {
	struct wl_display *dpy;
	struct wl_registry *reg;
	struct wl_compositor *comp;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct wl_pointer *pointer;
	struct wl_touch *touch;
	struct wl_keyboard *keyboard;
	struct xdg_wm_base *wm;
	struct zxdg_decoration_manager_v1 *deco_mgr;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct wp_cursor_shape_manager_v1 *cursor_mgr;
	struct wp_cursor_shape_device_v1 *cursor_dev;
	struct zwp_input_method_v1 *im;
	struct zwp_input_method_context_v1 *im_ctx;
	struct org_kde_kwin_fake_input *fake;
	struct wl_output *output;
	int out_w, out_h, mode_w, mode_h;
	struct nx2ui_surface *surfaces;
	struct nx2ui_surface *ptr_focus;
	double px, py;
	struct {
		struct nx2ui_surface *s;
		int32_t id;
		double x, y;
		int used;
	} tp[NX2UI_MAX_TOUCH];
	char *keymap;
	void (*keymap_cb)(struct nx2ui *ui, const char *keymap, void *data);
	void *keymap_data;
	const struct nx2ui_im_handlers *imh;
	void *im_data;
	struct nx2ui_watch_ent watches[NX2UI_MAX_WATCH];
	int nwatches;
	struct nx2ui_timer_ent timers[NX2UI_MAX_TIMER];
	int ntimers, timer_seq;
	int quit;
};

uint64_t nx2ui_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static struct nx2ui_surface *ui_surface_of(struct nx2ui *ui, struct wl_surface *wl)
{
	for (struct nx2ui_surface *s = ui->surfaces; s; s = s->next)
		if (s->wl == wl)
			return s;
	return NULL;
}

/* ---- pointer ---- */
static void ui_ptr_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *surf, wl_fixed_t x,
		      wl_fixed_t y)
{
	struct nx2ui *ui = d;
	ui->ptr_focus = ui_surface_of(ui, surf);
	ui->px = wl_fixed_to_double(x);
	ui->py = wl_fixed_to_double(y);
	if (ui->cursor_dev)
		wp_cursor_shape_device_v1_set_shape(ui->cursor_dev, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
	if (ui->ptr_focus && ui->ptr_focus->hd->motion)
		ui->ptr_focus->hd->motion(ui->ptr_focus, ui->px, ui->py, ui->ptr_focus->data);
}

static void ui_ptr_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *surf)
{
	struct nx2ui *ui = d;
	struct nx2ui_surface *s = ui->ptr_focus;
	ui->ptr_focus = NULL;
	if (s && s->hd->leave)
		s->hd->leave(s, s->data);
}

static void ui_ptr_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
	struct nx2ui *ui = d;
	ui->px = wl_fixed_to_double(x);
	ui->py = wl_fixed_to_double(y);
	struct nx2ui_surface *s = ui->ptr_focus;
	if (s && s->hd->motion)
		s->hd->motion(s, ui->px, ui->py, s->data);
}

static void ui_ptr_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
		       uint32_t state)
{
	struct nx2ui *ui = d;
	struct nx2ui_surface *s = ui->ptr_focus;
	if (!s)
		return;
	int b = button == BTN_LEFT ? 0 : button == BTN_RIGHT ? 1 : 2;
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		if (s->hd->press)
			s->hd->press(s, ui->px, ui->py, b, s->data);
	} else if (s->hd->release) {
		s->hd->release(s, ui->px, ui->py, b, s->data);
	}
}

static void ui_ptr_axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
	struct nx2ui *ui = d;
	struct nx2ui_surface *s = ui->ptr_focus;
	if (s && axis == WL_POINTER_AXIS_VERTICAL_SCROLL && s->hd->scroll)
		s->hd->scroll(s, wl_fixed_to_double(value) / 10.0, s->data);
}

static void ui_ptr_frame(void *d, struct wl_pointer *p) {}
static void ui_ptr_axis_source(void *d, struct wl_pointer *p, uint32_t source) {}
static void ui_ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis) {}
static void ui_ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t axis, int32_t discrete) {}

static const struct wl_pointer_listener pointer_listener = {
	.enter = ui_ptr_enter,
	.leave = ui_ptr_leave,
	.motion = ui_ptr_motion,
	.button = ui_ptr_button,
	.axis = ui_ptr_axis,
	.frame = ui_ptr_frame,
	.axis_source = ui_ptr_axis_source,
	.axis_stop = ui_ptr_axis_stop,
	.axis_discrete = ui_ptr_axis_discrete,
};

/* ---- touch (the console's touch screen, if the host passes it on) ---- */
static void ui_touch_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *surf,
		       int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	struct nx2ui *ui = d;
	struct nx2ui_surface *s = ui_surface_of(ui, surf);
	for (int i = 0; i < NX2UI_MAX_TOUCH; i++) {
		if (ui->tp[i].used)
			continue;
		ui->tp[i].used = 1;
		ui->tp[i].id = id;
		ui->tp[i].s = s;
		ui->tp[i].x = wl_fixed_to_double(x);
		ui->tp[i].y = wl_fixed_to_double(y);
		if (s && s->hd->press)
			s->hd->press(s, ui->tp[i].x, ui->tp[i].y, 0, s->data);
		return;
	}
}

static void ui_touch_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
	struct nx2ui *ui = d;
	for (int i = 0; i < NX2UI_MAX_TOUCH; i++) {
		if (!ui->tp[i].used || ui->tp[i].id != id)
			continue;
		struct nx2ui_surface *s = ui->tp[i].s;
		ui->tp[i].used = 0;
		if (s && s->hd->release)
			s->hd->release(s, ui->tp[i].x, ui->tp[i].y, 0, s->data);
		return;
	}
}

static void ui_touch_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	struct nx2ui *ui = d;
	for (int i = 0; i < NX2UI_MAX_TOUCH; i++) {
		if (!ui->tp[i].used || ui->tp[i].id != id)
			continue;
		ui->tp[i].x = wl_fixed_to_double(x);
		ui->tp[i].y = wl_fixed_to_double(y);
		struct nx2ui_surface *s = ui->tp[i].s;
		if (s && s->hd->motion)
			s->hd->motion(s, ui->tp[i].x, ui->tp[i].y, s->data);
		return;
	}
}

static void ui_touch_frame(void *d, struct wl_touch *t) {}

static void ui_touch_cancel(void *d, struct wl_touch *t)
{
	struct nx2ui *ui = d;
	for (int i = 0; i < NX2UI_MAX_TOUCH; i++) {
		if (ui->tp[i].used && ui->tp[i].s && ui->tp[i].s->hd->leave)
			ui->tp[i].s->hd->leave(ui->tp[i].s, ui->tp[i].s->data);
		ui->tp[i].used = 0;
	}
}

static const struct wl_touch_listener touch_listener = {
	.down = ui_touch_down,
	.up = ui_touch_up,
	.motion = ui_touch_motion,
	.frame = ui_touch_frame,
	.cancel = ui_touch_cancel,
};

/* ---- keyboard: only for the compositor's keymap (the OSK labels its keys
 * with it); this client never has the keyboard focus ---- */
static void ui_kb_keymap(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
	struct nx2ui *ui = d;
	if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0 && size < (64u << 20)) {
		char *text = malloc(size + 1);
		size_t got = 0;
		while (text && got < size) {
			ssize_t n = pread(fd, text + got, size - got, (off_t)got);
			if (n <= 0)
				break;
			got += (size_t)n;
		}
		if (text && got == size) {
			text[size] = 0;
			free(ui->keymap);
			ui->keymap = text;
			if (ui->keymap_cb)
				ui->keymap_cb(ui, ui->keymap, ui->keymap_data);
		} else {
			free(text);
		}
	}
	close(fd);
}

static void ui_kb_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {}
static void ui_kb_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {}
static void ui_kb_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {}
static void ui_kb_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock,
		    uint32_t group) {}
static void ui_kb_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = ui_kb_keymap,
	.enter = ui_kb_enter,
	.leave = ui_kb_leave,
	.key = ui_kb_key,
	.modifiers = ui_kb_mods,
	.repeat_info = ui_kb_repeat,
};

static void ui_seat_caps(void *d, struct wl_seat *seat, uint32_t caps)
{
	struct nx2ui *ui = d;
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ui->pointer) {
		ui->pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(ui->pointer, &pointer_listener, ui);
		if (ui->cursor_mgr)
			ui->cursor_dev = wp_cursor_shape_manager_v1_get_pointer(ui->cursor_mgr, ui->pointer);
	}
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !ui->touch) {
		ui->touch = wl_seat_get_touch(seat);
		wl_touch_add_listener(ui->touch, &touch_listener, ui);
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !ui->keyboard) {
		ui->keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(ui->keyboard, &keyboard_listener, ui);
	}
}

static void ui_seat_name(void *d, struct wl_seat *seat, const char *name) {}

static const struct wl_seat_listener seat_listener = { .capabilities = ui_seat_caps, .name = ui_seat_name };

/* ---- output size ---- */
static void ui_out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
			 const char *make, const char *model, int32_t transform) {}

static void ui_out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh)
{
	struct nx2ui *ui = d;
	if (flags & WL_OUTPUT_MODE_CURRENT) {
		ui->mode_w = w;
		ui->mode_h = h;
	}
}

static void ui_out_done(void *d, struct wl_output *o)
{
	struct nx2ui *ui = d;
	if (ui->mode_w > 0 && ui->mode_h > 0) {
		ui->out_w = ui->mode_w;
		ui->out_h = ui->mode_h;
	}
}

static void ui_out_scale(void *d, struct wl_output *o, int32_t factor) {}

static const struct wl_output_listener output_listener = {
	.geometry = ui_out_geometry,
	.mode = ui_out_mode,
	.done = ui_out_done,
	.scale = ui_out_scale,
};

/* ---- xdg_wm_base ---- */
static void ui_wm_ping(void *d, struct xdg_wm_base *wm, uint32_t serial)
{
	xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = { .ping = ui_wm_ping };

/* ---- input method (KWin's zwp_input_method_v1) ---- */
static void ui_ctx_surrounding(void *d, struct zwp_input_method_context_v1 *c, const char *text, uint32_t cursor,
			    uint32_t anchor) {}
static void ui_ctx_reset(void *d, struct zwp_input_method_context_v1 *c) {}
static void ui_ctx_content_type(void *d, struct zwp_input_method_context_v1 *c, uint32_t hint, uint32_t purpose) {}
static void ui_ctx_invoke(void *d, struct zwp_input_method_context_v1 *c, uint32_t button, uint32_t index) {}
static void ui_ctx_commit_state(void *d, struct zwp_input_method_context_v1 *c, uint32_t serial) {}
static void ui_ctx_language(void *d, struct zwp_input_method_context_v1 *c, const char *language) {}

static const struct zwp_input_method_context_v1_listener ctx_listener = {
	.surrounding_text = ui_ctx_surrounding,
	.reset = ui_ctx_reset,
	.content_type = ui_ctx_content_type,
	.invoke_action = ui_ctx_invoke,
	.commit_state = ui_ctx_commit_state,
	.preferred_language = ui_ctx_language,
};

static void ui_im_activate(void *d, struct zwp_input_method_v1 *im, struct zwp_input_method_context_v1 *ctx)
{
	struct nx2ui *ui = d;
	if (ui->im_ctx)
		zwp_input_method_context_v1_destroy(ui->im_ctx);
	ui->im_ctx = ctx;
	zwp_input_method_context_v1_add_listener(ctx, &ctx_listener, ui);
	if (ui->imh && ui->imh->activate)
		ui->imh->activate(ui, ui->im_data);
}

static void ui_im_deactivate(void *d, struct zwp_input_method_v1 *im, struct zwp_input_method_context_v1 *ctx)
{
	struct nx2ui *ui = d;
	if (ctx == ui->im_ctx)
		ui->im_ctx = NULL;
	zwp_input_method_context_v1_destroy(ctx);
	if (ui->imh && ui->imh->deactivate)
		ui->imh->deactivate(ui, ui->im_data);
}

static const struct zwp_input_method_v1_listener im_listener = {
	.activate = ui_im_activate,
	.deactivate = ui_im_deactivate,
};

/* ---- registry ---- */
static uint32_t ui_vmin(uint32_t a, uint32_t b)
{
	return a < b ? a : b;
}

static void ui_reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
	struct nx2ui *ui = d;
	if (!strcmp(iface, wl_compositor_interface.name)) {
		ui->comp = wl_registry_bind(r, name, &wl_compositor_interface, ui_vmin(version, 4));
	} else if (!strcmp(iface, wl_shm_interface.name)) {
		ui->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	} else if (!strcmp(iface, wl_seat_interface.name) && !ui->seat) {
		ui->seat = wl_registry_bind(r, name, &wl_seat_interface, ui_vmin(version, 5));
		wl_seat_add_listener(ui->seat, &seat_listener, ui);
	} else if (!strcmp(iface, wl_output_interface.name) && !ui->output) {
		ui->output = wl_registry_bind(r, name, &wl_output_interface, ui_vmin(version, 2));
		wl_output_add_listener(ui->output, &output_listener, ui);
	} else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		ui->wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(ui->wm, &wm_listener, ui);
	} else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name)) {
		ui->deco_mgr = wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
		ui->layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, ui_vmin(version, 4));
	} else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
		ui->cursor_mgr = wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwp_input_method_v1_interface.name)) {
		ui->im = wl_registry_bind(r, name, &zwp_input_method_v1_interface, 1);
		zwp_input_method_v1_add_listener(ui->im, &im_listener, ui);
	} else if (!strcmp(iface, org_kde_kwin_fake_input_interface.name)) {
		ui->fake = wl_registry_bind(r, name, &org_kde_kwin_fake_input_interface, ui_vmin(version, 4));
	}
}

static void ui_reg_remove(void *d, struct wl_registry *r, uint32_t name) {}

static const struct wl_registry_listener registry_listener = { .global = ui_reg_global, .global_remove = ui_reg_remove };

struct nx2ui *nx2ui_connect(void)
{
	struct nx2ui *ui = calloc(1, sizeof(*ui));
	if (!ui)
		return NULL;
	ui->out_w = 1280;
	ui->out_h = 720;
	ui->dpy = wl_display_connect(NULL);
	if (!ui->dpy) {
		free(ui);
		return NULL;
	}
	ui->reg = wl_display_get_registry(ui->dpy);
	if (!ui->reg || wl_registry_add_listener(ui->reg, &registry_listener, ui) < 0 ||
	    wl_display_roundtrip(ui->dpy) < 0)
		goto failed;
	if (ui->cursor_mgr && ui->pointer && !ui->cursor_dev)
		ui->cursor_dev = wp_cursor_shape_manager_v1_get_pointer(ui->cursor_mgr, ui->pointer);
	if (wl_display_roundtrip(ui->dpy) < 0)   /* seat capabilities, output mode */
		goto failed;
	/* the keymap follows the wl_keyboard made in the second roundtrip */
	for (int i = 0; i < 3 && ui->keyboard && !ui->keymap; i++)
		if (wl_display_roundtrip(ui->dpy) < 0)
			goto failed;
	if (!ui->comp || !ui->shm) {
		fprintf(stderr, "nx2ui: compositor without wl_compositor/wl_shm\n");
		goto failed;
	}
	return ui;
failed:
	nx2ui_disconnect(ui);
	return NULL;
}

struct wl_display *nx2ui_display(struct nx2ui *ui)
{
	return ui->dpy;
}

int nx2ui_has_layer_shell(struct nx2ui *ui)
{
	return ui->layer_shell != NULL;
}

int nx2ui_has_input_method(struct nx2ui *ui)
{
	return ui->im != NULL;
}

struct org_kde_kwin_fake_input *nx2ui_fake_input(struct nx2ui *ui)
{
	return ui->fake;
}

const char *nx2ui_keymap(struct nx2ui *ui)
{
	return ui->keymap;
}

void nx2ui_on_keymap(struct nx2ui *ui, void (*cb)(struct nx2ui *, const char *, void *), void *data)
{
	ui->keymap_cb = cb;
	ui->keymap_data = data;
}

void nx2ui_set_im_handlers(struct nx2ui *ui, const struct nx2ui_im_handlers *h, void *data)
{
	ui->imh = h;
	ui->im_data = data;
}

void nx2ui_output_size(struct nx2ui *ui, int *w, int *h)
{
	*w = ui->out_w;
	*h = ui->out_h;
}

/* ---- buffers ---- */
static void ui_buf_release(void *d, struct wl_buffer *b)
{
	((struct nx2ui_buffer *)d)->busy = 0;
}

static const struct wl_buffer_listener buffer_listener = { .release = ui_buf_release };

static int ui_shm_fd(size_t size)
{
	int fd = memfd_create("nx2ui", MFD_CLOEXEC);
	if (fd < 0) {
		const char *dir = getenv("XDG_RUNTIME_DIR");
		char path[256];
		snprintf(path, sizeof(path), "%s/nx2ui-XXXXXX", dir && *dir ? dir : "/tmp");
		fd = mkostemp(path, O_CLOEXEC);
		if (fd >= 0)
			unlink(path);
	}
	if (fd >= 0 && ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		fd = -1;
	}
	return fd;
}

static void ui_buffer_free(struct nx2ui_buffer *b)
{
	if (b->cs)
		cairo_surface_destroy(b->cs);
	if (b->wl)
		wl_buffer_destroy(b->wl);
	if (b->data)
		munmap(b->data, b->size);
	memset(b, 0, sizeof(*b));
}

static int ui_buffer_make(struct nx2ui_surface *s, struct nx2ui_buffer *b)
{
	int stride = s->w * 4;
	size_t size = (size_t)stride * (size_t)s->h;
	int fd = ui_shm_fd(size);
	if (fd < 0)
		return -1;
	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return -1;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(s->ui->shm, fd, (int32_t)size);
	b->wl = wl_shm_pool_create_buffer(pool, 0, s->w, s->h, stride,
					  s->opaque ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	wl_buffer_add_listener(b->wl, &buffer_listener, b);
	b->data = data;
	b->size = size;
	b->w = s->w;
	b->h = s->h;
	b->cs = cairo_image_surface_create_for_data(data, s->opaque ? CAIRO_FORMAT_RGB24 : CAIRO_FORMAT_ARGB32, s->w,
						     s->h, stride);
	return 0;
}

static void ui_frame_done(void *d, struct wl_callback *cb, uint32_t time)
{
	struct nx2ui_surface *s = d;
	wl_callback_destroy(cb);
	if (s->frame == cb)
		s->frame = NULL;
}

static const struct wl_callback_listener frame_listener = { .done = ui_frame_done };

static void ui_render(struct nx2ui_surface *s)
{
	if (!s->configured || !s->dirty || s->frame || s->w <= 0 || s->h <= 0)
		return;
	struct nx2ui_buffer *b = !s->buf[0].busy ? &s->buf[0] : !s->buf[1].busy ? &s->buf[1] : NULL;
	if (!b)
		return;   /* both with the compositor: wait for a release */
	if (b->w != s->w || b->h != s->h || !b->wl) {
		ui_buffer_free(b);
		if (ui_buffer_make(s, b) < 0) {
			fprintf(stderr, "nx2ui: no shm buffer %dx%d\n", s->w, s->h);
			s->dirty = 0;
			return;
		}
		s->damage_all = 1;
	}
	cairo_t *cr = cairo_create(b->cs);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	if (s->hd->draw)
		s->hd->draw(s, cr, s->w, s->h, s->data);
	cairo_destroy(cr);
	cairo_surface_flush(b->cs);
	wl_surface_attach(s->wl, b->wl, 0, 0);
	if (s->damage_all || s->dx1 <= s->dx0 || s->dy1 <= s->dy0)
		wl_surface_damage_buffer(s->wl, 0, 0, INT32_MAX, INT32_MAX);
	else
		wl_surface_damage_buffer(s->wl, s->dx0, s->dy0, s->dx1 - s->dx0, s->dy1 - s->dy0);
	s->frame = wl_surface_frame(s->wl);
	wl_callback_add_listener(s->frame, &frame_listener, s);
	wl_surface_commit(s->wl);
	b->busy = 1;
	s->dirty = 0;
	s->damage_all = 0;
	s->dx0 = s->dy0 = s->dx1 = s->dy1 = 0;
}

void nx2ui_redraw(struct nx2ui_surface *s, int x, int y, int w, int h)
{
	if (!s)
		return;
	if (w <= 0 || h <= 0) {
		s->damage_all = 1;
	} else if (s->dx1 <= s->dx0 || s->dy1 <= s->dy0) {
		s->dx0 = x;
		s->dy0 = y;
		s->dx1 = x + w;
		s->dy1 = y + h;
	} else {
		if (x < s->dx0) s->dx0 = x;
		if (y < s->dy0) s->dy0 = y;
		if (x + w > s->dx1) s->dx1 = x + w;
		if (y + h > s->dy1) s->dy1 = y + h;
	}
	s->dirty = 1;
}

static void ui_set_opaque_region(struct nx2ui_surface *s)
{
	if (!s->opaque)
		return;
	struct wl_region *r = wl_compositor_create_region(s->ui->comp);
	wl_region_add(r, 0, 0, s->w, s->h);
	wl_surface_set_opaque_region(s->wl, r);
	wl_region_destroy(r);
}

static void ui_apply_size(struct nx2ui_surface *s, int w, int h)
{
	int changed = w != s->w || h != s->h;
	s->w = w;
	s->h = h;
	if (changed) {
		ui_set_opaque_region(s);
		if (s->hd->resized)
			s->hd->resized(s, w, h, s->data);
	}
	s->configured = 1;
	s->dirty = 1;
	s->damage_all = 1;
}

/* ---- xdg toplevel ---- */
static void ui_xdg_surface_configure(void *d, struct xdg_surface *x, uint32_t serial)
{
	struct nx2ui_surface *s = d;
	xdg_surface_ack_configure(x, serial);
	ui_apply_size(s, s->pending_w > 0 ? s->pending_w : s->w, s->pending_h > 0 ? s->pending_h : s->h);
}

static const struct xdg_surface_listener xdg_surface_listener = { .configure = ui_xdg_surface_configure };

static void ui_top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{
	struct nx2ui_surface *s = d;
	s->pending_w = w;
	s->pending_h = h;
}

static void ui_top_close(void *d, struct xdg_toplevel *t)
{
	struct nx2ui_surface *s = d;
	if (s->hd->closed)
		s->hd->closed(s, s->data);
}

static void ui_top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) {}
static void ui_top_caps(void *d, struct xdg_toplevel *t, struct wl_array *caps) {}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = ui_top_configure,
	.close = ui_top_close,
	.configure_bounds = ui_top_bounds,
	.wm_capabilities = ui_top_caps,
};

static struct nx2ui_surface *ui_surface_new(struct nx2ui *ui, enum nx2ui_kind kind, const struct nx2ui_handlers *hd,
					 void *data)
{
	struct nx2ui_surface *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->ui = ui;
	s->kind = kind;
	s->hd = hd;
	s->data = data;
	s->wl = wl_compositor_create_surface(ui->comp);
	s->next = ui->surfaces;
	ui->surfaces = s;
	return s;
}

struct nx2ui_surface *nx2ui_toplevel(struct nx2ui *ui, const char *title, const char *app_id, int w, int h,
				     const struct nx2ui_handlers *hd, void *data)
{
	if (!ui->wm)
		return NULL;
	struct nx2ui_surface *s = ui_surface_new(ui, NX2UI_TOPLEVEL, hd, data);
	if (!s)
		return NULL;
	s->w = w;
	s->h = h;
	s->opaque = 1;
	s->xdg = xdg_wm_base_get_xdg_surface(ui->wm, s->wl);
	xdg_surface_add_listener(s->xdg, &xdg_surface_listener, s);
	s->top = xdg_surface_get_toplevel(s->xdg);
	xdg_toplevel_add_listener(s->top, &toplevel_listener, s);
	xdg_toplevel_set_title(s->top, title);
	xdg_toplevel_set_app_id(s->top, app_id);
	xdg_toplevel_set_min_size(s->top, 320, 240);
	if (ui->deco_mgr) {
		s->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(ui->deco_mgr, s->top);
		zxdg_toplevel_decoration_v1_set_mode(s->deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
	ui_set_opaque_region(s);
	wl_surface_commit(s->wl);
	return s;
}

void nx2ui_set_title(struct nx2ui_surface *s, const char *title)
{
	if (s && s->top)
		xdg_toplevel_set_title(s->top, title);
}

/* ---- layer surface ---- */
static void ui_layer_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h)
{
	struct nx2ui_surface *s = d;
	zwlr_layer_surface_v1_ack_configure(l, serial);
	ui_apply_size(s, w ? (int)w : s->spec.width, h ? (int)h : s->spec.height);
}

static void ui_layer_closed(void *d, struct zwlr_layer_surface_v1 *l)
{
	struct nx2ui_surface *s = d;
	if (s->hd->closed)
		s->hd->closed(s, s->data);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = ui_layer_configure,
	.closed = ui_layer_closed,
};

struct nx2ui_surface *nx2ui_layer(struct nx2ui *ui, const struct nx2ui_layer_spec *spec,
				  const struct nx2ui_handlers *hd, void *data)
{
	if (!ui->layer_shell)
		return NULL;
	struct nx2ui_surface *s = ui_surface_new(ui, NX2UI_LAYER, hd, data);
	if (!s)
		return NULL;
	s->spec = *spec;
	s->opaque = spec->opaque;
	s->layer = zwlr_layer_shell_v1_get_layer_surface(ui->layer_shell, s->wl, NULL, (uint32_t)spec->layer,
							  spec->name ? spec->name : "nx2ui");
	if (!s->layer || zwlr_layer_surface_v1_add_listener(s->layer, &layer_listener, s) < 0) {
		nx2ui_destroy(s);
		return NULL;
	}
	zwlr_layer_surface_v1_set_size(s->layer, (uint32_t)spec->width, (uint32_t)spec->height);
	zwlr_layer_surface_v1_set_anchor(s->layer, spec->anchor);
	zwlr_layer_surface_v1_set_exclusive_zone(s->layer, spec->exclusive_zone);
	zwlr_layer_surface_v1_set_margin(s->layer, spec->margin_top, spec->margin_right, spec->margin_bottom,
					 spec->margin_left);
	zwlr_layer_surface_v1_set_keyboard_interactivity(s->layer, (uint32_t)spec->keyboard);
	wl_surface_commit(s->wl);
	return s;
}

void nx2ui_destroy(struct nx2ui_surface *s)
{
	if (!s)
		return;
	struct nx2ui *ui = s->ui;
	for (struct nx2ui_surface **p = &ui->surfaces; *p; p = &(*p)->next) {
		if (*p == s) {
			*p = s->next;
			break;
		}
	}
	if (ui->ptr_focus == s)
		ui->ptr_focus = NULL;
	for (int i = 0; i < NX2UI_MAX_TOUCH; i++)
		if (ui->tp[i].s == s)
			ui->tp[i].used = 0;
	if (s->frame)
		wl_callback_destroy(s->frame);
	if (s->deco)
		zxdg_toplevel_decoration_v1_destroy(s->deco);
	if (s->top)
		xdg_toplevel_destroy(s->top);
	if (s->xdg)
		xdg_surface_destroy(s->xdg);
	if (s->layer)
		zwlr_layer_surface_v1_destroy(s->layer);
	wl_surface_destroy(s->wl);
	ui_buffer_free(&s->buf[0]);
	ui_buffer_free(&s->buf[1]);
	free(s);
}

void nx2ui_size(struct nx2ui_surface *s, int *w, int *h)
{
	*w = s->w;
	*h = s->h;
}

/* ---- loop ---- */
int nx2ui_watch(struct nx2ui *ui, int fd, short events, nx2ui_fd_cb cb, void *data)
{
	if (ui->nwatches >= NX2UI_MAX_WATCH)
		return -1;
	ui->watches[ui->nwatches++] = (struct nx2ui_watch_ent){ fd, events, cb, data };
	return 0;
}

void nx2ui_unwatch(struct nx2ui *ui, int fd)
{
	for (int i = 0; i < ui->nwatches; i++) {
		if (ui->watches[i].fd == fd) {
			ui->watches[i] = ui->watches[--ui->nwatches];
			return;
		}
	}
}

int nx2ui_timer(struct nx2ui *ui, int ms, nx2ui_timer_cb cb, void *data)
{
	if (ui->ntimers >= NX2UI_MAX_TIMER)
		return -1;
	int id = ++ui->timer_seq;
	ui->timers[ui->ntimers++] = (struct nx2ui_timer_ent){ id, nx2ui_now_ms() + (uint64_t)(ms > 0 ? ms : 0), cb,
							      data };
	return id;
}

void nx2ui_timer_cancel(struct nx2ui *ui, int id)
{
	for (int i = 0; i < ui->ntimers; i++) {
		if (ui->timers[i].id == id) {
			ui->timers[i] = ui->timers[--ui->ntimers];
			return;
		}
	}
}

void nx2ui_quit(struct nx2ui *ui)
{
	ui->quit = 1;
}

int nx2ui_run(struct nx2ui *ui)
{
	ui->quit = 0;
	while (!ui->quit) {
		for (struct nx2ui_surface *s = ui->surfaces; s; s = s->next)
			ui_render(s);
		while (wl_display_prepare_read(ui->dpy) != 0)
			if (wl_display_dispatch_pending(ui->dpy) < 0 || ui->quit)
				return ui->quit ? 0 : -1;
		int blocked = wl_display_flush(ui->dpy) < 0;
		if (blocked && errno != EAGAIN) {
			wl_display_cancel_read(ui->dpy);
			return -1;
		}
		struct pollfd p[1 + NX2UI_MAX_WATCH];
		int n = 1;
		p[0] = (struct pollfd){ .fd = wl_display_get_fd(ui->dpy), .events = POLLIN | (blocked ? POLLOUT : 0) };
		for (int i = 0; i < ui->nwatches; i++)
			p[n++] = (struct pollfd){ .fd = ui->watches[i].fd, .events = ui->watches[i].events };
		int timeout = -1;
		uint64_t now = nx2ui_now_ms();
		for (int i = 0; i < ui->ntimers; i++) {
			int64_t left = (int64_t)(ui->timers[i].due - now);
			int t = left < 0 ? 0 : left > 3600000 ? 3600000 : (int)left;
			if (timeout < 0 || t < timeout)
				timeout = t;
		}
		int r = poll(p, (nfds_t)n, timeout);
		if (r < 0 && errno != EINTR) {
			wl_display_cancel_read(ui->dpy);
			return -1;
		}
		if (r > 0 && (p[0].revents & POLLIN)) {
			if (wl_display_read_events(ui->dpy) < 0)
				return -1;
		} else {
			wl_display_cancel_read(ui->dpy);
		}
		if (r > 0 && (p[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
			return -1;
		if (wl_display_dispatch_pending(ui->dpy) < 0)
			return -1;
		/* fd callbacks may add or remove watches: work on a copy */
		struct nx2ui_watch_ent w[NX2UI_MAX_WATCH];
		int nw = ui->nwatches;
		memcpy(w, ui->watches, sizeof(w[0]) * (size_t)nw);
		for (int i = 0; r > 0 && i < nw && i + 1 < n; i++) {
			if (p[i + 1].revents && p[i + 1].fd == w[i].fd)
				w[i].cb(ui, w[i].fd, p[i + 1].revents, w[i].data);
		}
		now = nx2ui_now_ms();
		for (int i = 0; i < ui->ntimers;) {
			if ((int64_t)(ui->timers[i].due - now) <= 0) {
				struct nx2ui_timer_ent t = ui->timers[i];
				ui->timers[i] = ui->timers[--ui->ntimers];
				t.cb(ui, t.data);
				i = 0;   /* the callback may have changed the list */
				continue;
			}
			i++;
		}
	}
	wl_display_flush(ui->dpy);
	return 0;
}

void nx2ui_disconnect(struct nx2ui *ui)
{
	if (!ui)
		return;
	while (ui->surfaces)
		nx2ui_destroy(ui->surfaces);
	if (ui->im_ctx)
		zwp_input_method_context_v1_destroy(ui->im_ctx);
	if (ui->dpy) {
		wl_display_flush(ui->dpy);
		wl_display_disconnect(ui->dpy);
	}
	free(ui->keymap);
	free(ui);
}

/* ---- drawing ---- */
void nx2ui_rgb(cairo_t *cr, uint32_t rgb)
{
	cairo_set_source_rgb(cr, (rgb >> 16 & 0xff) / 255.0, (rgb >> 8 & 0xff) / 255.0, (rgb & 0xff) / 255.0);
}

void nx2ui_rgba(cairo_t *cr, uint32_t rgb, double a)
{
	cairo_set_source_rgba(cr, (rgb >> 16 & 0xff) / 255.0, (rgb >> 8 & 0xff) / 255.0, (rgb & 0xff) / 255.0, a);
}

void nx2ui_round_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -1.5707963, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, 1.5707963);
	cairo_arc(cr, x + r, y + h - r, r, 1.5707963, 3.1415927);
	cairo_arc(cr, x + r, y + r, r, 3.1415927, 4.712389);
	cairo_close_path(cr);
}

/* Noto Sans (Plasma's font) has no arrows/keyboard symbols; the toy font
 * API of cairo uses one font per call, so such labels take DejaVu Sans */
static const char *ui_family_for(const char *text)
{
	for (const unsigned char *p = (const unsigned char *)text; *p; p++)
		if (*p == 0xe2 && p[1] && (p[1] == 0x86 || p[1] == 0x87 || p[1] == 0x8c || p[1] == 0x8e || p[1] == 0x8f ||
					  p[1] == 0x96 || p[1] == 0x97 || p[1] == 0x9c || p[1] == 0x9d))
			return "DejaVu Sans";
	return NX2UI_FONT;
}

double nx2ui_text_width(cairo_t *cr, const char *family, const char *text, double size, int bold)
{
	cairo_select_font_face(cr, family ? family : ui_family_for(text), CAIRO_FONT_SLANT_NORMAL,
			       bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, size);
	cairo_text_extents_t e;
	cairo_text_extents(cr, text, &e);
	return e.x_advance;
}

void nx2ui_text_f(cairo_t *cr, const char *family, double x, double y, double w, double h, const char *text,
		  double size, int bold, int align)
{
	if (!text || !*text)
		return;
	double tw = nx2ui_text_width(cr, family, text, size, bold);
	cairo_font_extents_t fe;
	cairo_font_extents(cr, &fe);
	double tx = align < 0 ? x : align > 0 ? x + w - tw : x + (w - tw) / 2;
	double ty = y + (h - (fe.ascent + fe.descent)) / 2 + fe.ascent;
	cairo_move_to(cr, tx, ty);
	cairo_show_text(cr, text);
}

void nx2ui_text(cairo_t *cr, double x, double y, double w, double h, const char *text, double size, int bold,
		int align)
{
	nx2ui_text_f(cr, NULL, x, y, w, h, text, size, bold, align);
}
