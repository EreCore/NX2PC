/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2ui - a very small Wayland client toolkit for NX2PC's own desktop
 * helpers (nx2-osk, nx2-test): wl_shm buffers drawn with cairo, xdg-shell
 * toplevels with server-side decorations, wlr-layer-shell overlays, pointer
 * and touch input, fd watches and timers in one poll loop.
 *
 * Why not Qt/GTK: on NX2PC no library is shared between processes and
 * every one is loaded as an image of its own; a Qt Widgets program needs
 * ~4-8 s and 150+ MiB before its first frame on the console, these helpers
 * load libwayland-client, cairo (+ pixman/freetype/fontconfig) and
 * libxkbcommon only and draw their first frame in well under a second.
 * Drawing happens only when something changed (no animation loop), and only
 * the changed rectangles are reported as damage, so KWin (CPU compositing)
 * re-composites as little as possible.
 *
 * Single translation unit: a program includes "../nx2ui/nx2ui.c" (which
 * includes the generated protocol code), so tools/make-overlay.py builds it
 * with one compiler call like its other guest programs.
 */
#ifndef NX2UI_H
#define NX2UI_H
#include <stdint.h>
#include <cairo/cairo.h>
#include <wayland-client.h>

struct nx2ui;
struct nx2ui_surface;

enum nx2ui_kind { NX2UI_TOPLEVEL, NX2UI_LAYER };

/* layer-shell values (wlr-layer-shell-unstable-v1) */
enum { NX2UI_LAYER_BACKGROUND = 0, NX2UI_LAYER_BOTTOM = 1, NX2UI_LAYER_TOP = 2, NX2UI_LAYER_OVERLAY = 3 };
enum { NX2UI_ANCHOR_TOP = 1, NX2UI_ANCHOR_BOTTOM = 2, NX2UI_ANCHOR_LEFT = 4, NX2UI_ANCHOR_RIGHT = 8 };

struct nx2ui_handlers {
	/* draw the whole surface (w x h); cr is cleared to nothing */
	void (*draw)(struct nx2ui_surface *s, cairo_t *cr, int w, int h, void *data);
	/* button 0: primary (left button, touch, Joy-Con A), 1: secondary */
	void (*press)(struct nx2ui_surface *s, double x, double y, int button, void *data);
	void (*release)(struct nx2ui_surface *s, double x, double y, int button, void *data);
	void (*motion)(struct nx2ui_surface *s, double x, double y, void *data);
	void (*leave)(struct nx2ui_surface *s, void *data);
	/* vertical scroll in "lines" (positive: down) */
	void (*scroll)(struct nx2ui_surface *s, double lines, void *data);
	/* new size from the compositor (before the next draw) */
	void (*resized)(struct nx2ui_surface *s, int w, int h, void *data);
	/* the compositor asked to close (toplevel) or closed the layer surface */
	void (*closed)(struct nx2ui_surface *s, void *data);
};

struct nx2ui_layer_spec {
	int layer;             /* NX2UI_LAYER_* */
	uint32_t anchor;       /* NX2UI_ANCHOR_* */
	int width, height;     /* 0: stretched between opposite anchors */
	int exclusive_zone;    /* > 0 reserves space, 0 none, -1 ignore others */
	int margin_top, margin_right, margin_bottom, margin_left;
	int keyboard;          /* keyboard interactivity: 0 none (never takes focus) */
	int opaque;            /* XRGB buffer + opaque region (no blending in KWin) */
	const char *name;      /* layer namespace */
};

struct nx2ui_im_handlers {
	/* zwp_input_method_v1 (only when KWin started this program as its input
	 * method): a text field got / lost the focus */
	void (*activate)(struct nx2ui *ui, void *data);
	void (*deactivate)(struct nx2ui *ui, void *data);
};

struct nx2ui *nx2ui_connect(void);
void nx2ui_disconnect(struct nx2ui *ui);
int nx2ui_has_layer_shell(struct nx2ui *ui);
int nx2ui_has_input_method(struct nx2ui *ui);
/* the compositor's keymap (xkb text), NULL until the seat's keyboard sent it */
const char *nx2ui_keymap(struct nx2ui *ui);
void nx2ui_on_keymap(struct nx2ui *ui, void (*cb)(struct nx2ui *ui, const char *keymap, void *data), void *data);
void nx2ui_set_im_handlers(struct nx2ui *ui, const struct nx2ui_im_handlers *h, void *data);
/* output size (first output), 1280x720 until it is known */
void nx2ui_output_size(struct nx2ui *ui, int *w, int *h);
struct wl_display *nx2ui_display(struct nx2ui *ui);
/* KWin's org_kde_kwin_fake_input, if this client may use it (else NULL) */
struct org_kde_kwin_fake_input *nx2ui_fake_input(struct nx2ui *ui);

struct nx2ui_surface *nx2ui_toplevel(struct nx2ui *ui, const char *title, const char *app_id, int w, int h,
				     const struct nx2ui_handlers *hd, void *data);
struct nx2ui_surface *nx2ui_layer(struct nx2ui *ui, const struct nx2ui_layer_spec *spec,
				  const struct nx2ui_handlers *hd, void *data);
void nx2ui_destroy(struct nx2ui_surface *s);
void nx2ui_size(struct nx2ui_surface *s, int *w, int *h);
/* draw again at the next frame; damage x,y,w,h (or all with w <= 0) */
void nx2ui_redraw(struct nx2ui_surface *s, int x, int y, int w, int h);
void nx2ui_set_title(struct nx2ui_surface *s, const char *title);

/* main loop */
typedef void (*nx2ui_fd_cb)(struct nx2ui *ui, int fd, short revents, void *data);
typedef void (*nx2ui_timer_cb)(struct nx2ui *ui, void *data);
int nx2ui_watch(struct nx2ui *ui, int fd, short events, nx2ui_fd_cb cb, void *data);
void nx2ui_unwatch(struct nx2ui *ui, int fd);
int nx2ui_timer(struct nx2ui *ui, int ms, nx2ui_timer_cb cb, void *data);   /* one-shot; returns id */
void nx2ui_timer_cancel(struct nx2ui *ui, int id);
int nx2ui_run(struct nx2ui *ui);   /* until nx2ui_quit or the connection fails; 0 = quit */
void nx2ui_quit(struct nx2ui *ui);
uint64_t nx2ui_now_ms(void);

/* drawing helpers (Breeze Dark colours) */
#define NX2UI_FONT "Noto Sans"
#define NX2UI_MONO "Hack"
void nx2ui_rgb(cairo_t *cr, uint32_t rgb);
void nx2ui_rgba(cairo_t *cr, uint32_t rgb, double a);
void nx2ui_round_rect(cairo_t *cr, double x, double y, double w, double h, double r);
/* text in the box: centred (align 0), left (-1) or right aligned (1), one
 * line; family NULL: NX2UI_FONT, or DejaVu Sans for arrows and symbols */
void nx2ui_text(cairo_t *cr, double x, double y, double w, double h, const char *text, double size, int bold,
		int align);
void nx2ui_text_f(cairo_t *cr, const char *family, double x, double y, double w, double h, const char *text,
		  double size, int bold, int align);
double nx2ui_text_width(cairo_t *cr, const char *family, const char *text, double size, int bold);

#endif
