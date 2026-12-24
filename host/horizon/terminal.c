/* SPDX-License-Identifier: GPL-2.0-or-later
 * The interactive terminal on the console: a login bash of the Arch Linux
 * ARM system on a pty of the kernel (term/session.c), shown by the terminal
 * emulator (term/vt.c) in a 1280x720 framebuffer. Input: USB keyboard
 * (German or US layout), controller, on-screen keyboard (controller and
 * touch). Plus opens the menu: desktop, layout and exit.
 */
#include <stdio.h>
#include <sys/stat.h>
#include <string.h>
#include <switch.h>
#include <lkl.h>

#include "terminal.h"
#include "gfxmode.h"
#include "font.h"
#include "keys.h"
#include "menu.h"
#include "nx2diag.h"
#include "nx2prof.h"
#include "nx2host.h"
#include "nx2kernel.h"
#include "nx2gpu.h"
#include "osk.h"
#include "render.h"
#include "rt.h"
#include "session.h"
#include "vt.h"

#define SW 1280
#define SH 720
#define COLS 106
#define ROWS 32
#define X0 ((SW - COLS * 12) / 2)
#define Y0 ((SH - ROWS * 22) / 2)
#define REPEAT_DELAY_NS 380000000ULL
#define REPEAT_NS 45000000ULL

static struct nx2vt vt;
static struct nx2_session ses;
static struct nx2_osk osk;
static Framebuffer fb;
static volatile int fb_open;
static int layout = NX2_LAYOUT_US;
static int osk_on, menu_on, menu_sel, help_on = 1;
static char menu_msg[240];

static void reply(void *ctx, const char *d, size_t n)
{
	(void)ctx;
	nx2_session_write(&ses, d, n);
}

static void tsend(const char *b, size_t n)
{
	if (n && !ses.ended) {
		if (vt.view)
			nx2vt_scroll_view(&vt, -vt.view);   /* typing returns to the live screen */
		nx2_session_write(&ses, b, n);
	}
}

static void note(const char *s) { nx2vt_write(&vt, s, strlen(s)); }

/* ---- drawing ---- */
/* ---- the screen: libnx's framebuffer (libounce's CPU window) until a
 * graphical session, then OunceVK's EGL surface (nx2gpu.h) for the rest of
 * the run. A process has one GSV GPU session; the CPU window holds it, so
 * OunceVK (EGL, Vulkan) could never open while the framebuffer was open
 * (hardware sessions 30-37: gsvRegisterFrame, then gsvOpenGpu 0x200f3).
 * Standard Switch 2 libounce apps hand the screen over the same way. */
static int gl_screen;

static u32 *screen_begin(u32 *stride)
{
	if (gl_screen) {
		*stride = SW * 4;
		return nx2h_gpu_present_pixels();
	}
	return fb_open ? framebufferBegin(&fb, stride) : NULL;
}

static void screen_end(void)
{
	if (gl_screen)
		nx2h_gpu_present();
	else if (fb_open)
		framebufferEnd(&fb);
}

/* Before a graphical session. The guest's KDE then finds EGL (nx2-gpu-env.sh
 * probes it at its start). sdmc:/switch/NX2PC/gpu-aus keeps the CPU
 * framebuffer (and software rendering). Returns 1 on OunceVK, 0 on the
 * framebuffer, -1 without a screen. */
static int screen_to_gpu(void)
{
	if (gl_screen)
		return 1;
	struct stat sb;
	if (!stat("sdmc:/switch/NX2PC/gpu-aus", &sb)) {
		NX2_LOGI(GFX, 16327, "screen: gpu-aus present, CPU framebuffer kept");
		return 0;
	}
	struct nx2_gpu_info gi;
	nx2h_gpu_info(&gi);
	if (!(gi.flags & NX2_GPU_FLAG_OUNCEVK) || nx2h_info()->sysres_total < (8ULL << 20))
		return 0;
	NX2_OP(GFX, 16328, "screen: close the CPU framebuffer for OunceVK");
	if (fb_open) {
		framebufferClose(&fb);
		fb_open = 0;
	}
	if (nx2h_gpu_present_open(SW, SH) == 0) {
		nx2prof_set_driver("GPU-Bridge", gi.driver_info);
		gl_screen = 1;
		return 1;
	}
	nx2prof_set_driver("GPU-Bridge", "OunceVK screen initialization failed");
	if (R_SUCCEEDED(framebufferCreate(&fb, nwindowGetDefault(), SW, SH, PIXEL_FORMAT_RGBA_8888, 2))) {
		fb_open = 1;
		framebufferMakeLinear(&fb);
		NX2_LOGW(GFX, 16329, "screen: OunceVK not available, back on the CPU framebuffer (software rendering)");
		return 0;
	}
	NX2_LOGE(GFX, 16329, "screen: neither OunceVK nor the CPU framebuffer (bridge still works)");
	return -1;
}

static void draw(int cursor_on, const struct nx2_term_host *host)
{
	u32 stride;
	u32 *px = screen_begin(&stride);
	if (!px)
		return;
	struct nx2_canvas c = { px, (int)(stride / 4), SW, SH };
	nx2_fill_rect(&c, 0, 0, SW, SH, NX2_BG);
	int shift = 0;
	if (osk_on) {
		/* keep the cursor line above the keyboard */
		int bottom = Y0 + (vt.c.y + 1) * 22;
		if (bottom > osk.y - 4)
			shift = bottom - (osk.y - 4);
	}
	nx2_render_vt(&c, &nx2_font_12x22, &vt, X0, Y0 - shift, cursor_on && !menu_on);
	if (osk_on)
		nx2_osk_draw(&osk, &c, &nx2_font_12x22);
	if (menu_on) {
		const char *bridge = NULL;
		(void)host;
		char disk[100];
		nx2k_disk_text(disk, sizeof(disk), NULL, 0);
		nx2_menu_draw(&c, menu_sel, layout, menu_msg, bridge, disk);
	}
	screen_end();
}

/* ---- input ---- */
struct rep { u64 next; int active; };

static int repeat(struct rep *r, int held, int down, u64 now)
{
	if (down) {
		r->active = 1;
		r->next = now + REPEAT_DELAY_NS;
		return 1;
	}
	if (!held) {
		r->active = 0;
		return 0;
	}
	if (r->active && now >= r->next) {
		r->next = now + REPEAT_NS;
		return 1;
	}
	return 0;
}

static int kb_mods(const HidKeyboardState *ks)
{
	u64 m = ks->modifiers;
	int r = 0;
	if (m & HidKeyboardModifier_Shift) r |= NX2KM_SHIFT;
	if (m & HidKeyboardModifier_Control) r |= NX2KM_CTRL;
	if (m & HidKeyboardModifier_LeftAlt) r |= NX2KM_ALT;
	if (m & HidKeyboardModifier_RightAlt) r |= layout == NX2_LAYOUT_DE ? NX2KM_ALTGR : NX2KM_ALT;
	if (m & HidKeyboardModifier_CapsLock) r |= NX2KM_CAPS;
	return r;
}

/* USB keyboard: newly pressed keys, and repeat of the last one held */
static u64 kb_prev[4];
static int kb_last;
static u64 kb_next;

static void keyboard(u64 now)
{
	HidKeyboardState ks;
	if (hidGetKeyboardStates(&ks, 1) < 1)
		return;
	int mods = kb_mods(&ks);
	char out[16];
	for (int u = 4; u < 224; u++) {
		int on = hidKeyboardStateGetKey(&ks, (HidKeyboardKey)u);
		int was = (kb_prev[u / 64] >> (u % 64)) & 1;
		if (on && !was) {
			/* Shift+PageUp/Down: scroll back, as in most terminals */
			if ((mods & NX2KM_SHIFT) && (u == NX2K_PAGEUP || u == NX2K_PAGEDOWN)) {
				nx2vt_scroll_view(&vt, u == NX2K_PAGEUP ? ROWS / 2 : -ROWS / 2);
			} else {
				tsend(out, nx2_key_bytes(u, mods, layout, vt.app_cursor, out));
			}
			kb_last = u;
			kb_next = now + REPEAT_DELAY_NS;
		}
	}
	if (kb_last && hidKeyboardStateGetKey(&ks, (HidKeyboardKey)kb_last)) {
		if (now >= kb_next) {
			tsend(out, nx2_key_bytes(kb_last, mods, layout, vt.app_cursor, out));
			kb_next = now + REPEAT_NS;
		}
	} else {
		kb_last = 0;
	}
	for (int i = 0; i < 4; i++)
		kb_prev[i] = ks.keys[i];
}

static int touch_was;

static void touch(void)
{
	HidTouchScreenState ts;
	if (hidGetTouchScreenStates(&ts, 1) < 1)
		return;
	int now_on = ts.count > 0;
	if (now_on && !touch_was && osk_on) {
		char out[16];
		int r = nx2_osk_touch(&osk, (int)ts.touches[0].x, (int)ts.touches[0].y, vt.app_cursor, out);
		if (r > 0)
			tsend(out, (size_t)r);
	}
	touch_was = now_on;
}

static int start_shell(void)
{
	nx2vt_reset(&vt);
	if (help_on)
		note("\x1b[90mNX2PC terminal   Y: Keyboard   A: Enter   B: Backspace   X: Tab\r\n"
		     "ZL: Ctrl+C   ZR: Esc   L/R: Scroll   Plus: Menu (network, exit)\x1b[0m\r\n");
	int rc = nx2_session_start(&ses, COLS, ROWS, "/usr/bin/bash");
	if (rc) {
		char m[120];
		snprintf(m, sizeof(m), "\r\nShell failed to start (%d). Plus: Menu\r\n", rc);
		note(m);
	}
	return rc;
}

int nx2_terminal_run(PadState *pad, const struct nx2_term_host *host, int *exit_requested)
{
	NX2_OP(BOOT, 2310, "Terminal: framebufferCreate");
	if (R_FAILED(framebufferCreate(&fb, nwindowGetDefault(), SW, SH, PIXEL_FORMAT_RGBA_8888, 2))) {
		NX2_LOGE(BOOT, 2311, "terminal: framebuffer not created");
		return -1;
	}
	fb_open = 1;
	framebufferMakeLinear(&fb);
	if (nx2vt_init(&vt, COLS, ROWS, 2000)) {
		framebufferClose(&fb);
		fb_open = 0;
		return -1;
	}
	nx2vt_set_reply(&vt, reply, NULL);
	nx2_osk_init(&osk);
	nx2_osk_layout(&osk, SW, SH);
	hidInitializeKeyboard();
	hidInitializeTouchScreen();
	nx2_set_hostname();
	NX2_OP(BOOT, 2312, "Terminal: start shell");
	start_shell();
	NX2_LOGI(BOOT, 2313, "terminal open, layout %s", layout == NX2_LAYOUT_DE ? "de" : "us");

	struct rep rup = { 0, 0 }, rdown = { 0, 0 }, rleft = { 0, 0 }, rright = { 0, 0 }, rbs = { 0, 0 };
	unsigned drawn = ~0u;
	int cursor_on = 1, ui_dirty = 1, result = 0, ended_shown = 0;
	const char *resumed = NULL;
	u64 blink = nx2h_monotonic_ns();
	char buf[4096];
	for (;;) {
		if (nx2h_fatal_requested()) {
			result = 0;
			break;
		}
		if (!appletMainLoop()) {
			*exit_requested = 1;
			result = 1;
			break;
		}
		u64 now = nx2h_monotonic_ns();
		/* guest output */
		for (int i = 0; i < 16; i++) {
			long n = nx2_session_read(&ses, buf, sizeof(buf));
			if (n <= 0)
				break;
			nx2vt_write(&vt, buf, (size_t)n);
		}
		if (!ses.ended && nx2_session_poll(&ses) && !ended_shown) {
			char m[160];
			snprintf(m, sizeof(m), "\r\n\x1b[33m[Shell exited with status %d. A: New shell · Plus: Menu]\x1b[0m\r\n", ses.status);
			note(m);
			ended_shown = 1;
		}
		nx2_reap_threads();
		nx2_gfxmode_pending(0);

		padUpdate(pad);
		u64 down = padGetButtonsDown(pad), held = padGetButtons(pad);
		char out[16];
		if (menu_on) {
			if (down & (HidNpadButton_Up | HidNpadButton_StickLUp))
				menu_sel = (menu_sel + nx2_menu_count - 1) % nx2_menu_count;
			if (down & (HidNpadButton_Down | HidNpadButton_StickLDown))
				menu_sel = (menu_sel + 1) % nx2_menu_count;
			if (down & (HidNpadButton_B | HidNpadButton_Plus))
				menu_on = 0;
			if (down & HidNpadButton_A) {
				switch (nx2_menu[menu_sel].act) {
				case M_BACK: menu_on = 0; break;
				case M_NET:
					snprintf(menu_msg, sizeof(menu_msg), "Enabling network ...");
					draw(0, host);
					if (host && host->net_on)
						host->net_on(menu_msg, sizeof(menu_msg));
					break;
				case M_WIFI:
					snprintf(menu_msg, sizeof(menu_msg), "Opening Wi-Fi selector ...");
					draw(0, host);
					if (host && host->wifi_select)
						host->wifi_select(menu_msg, sizeof(menu_msg));
					break;
				case M_BRIDGE_ON:
					if (host && host->bridge_on)
						host->bridge_on(menu_msg, sizeof(menu_msg));
					break;
				case M_BRIDGE_REVOKE:
					if (host && host->bridge_revoke)
						host->bridge_revoke(menu_msg, sizeof(menu_msg));
					break;
				case M_DISK: {
					char line[100];
					nx2k_disk_limit_next();
					nx2k_disk_text(line, sizeof(line), menu_msg, sizeof(menu_msg));
					break;
				}
				case M_LAYOUT:
					layout = layout == NX2_LAYOUT_DE ? NX2_LAYOUT_US : NX2_LAYOUT_DE;
					break;
				case M_HELP: help_on = !help_on; break;
				case M_EXIT: goto leave;
				case M_GFX: {
					if (nx2_gfxmode_pending(0)) {
						snprintf(menu_msg, sizeof(menu_msg), "Waiting for the previous graphics session to close.");
						break;
					}
					/* Plasma needs ~700 code images (KWin, shell, services); under Civ VII
					 * the 2 MiB kernel resource holds ~200 (hardware 0.4.1: Dolphin alone
					 * reached 2040 KiB). NX2PC keeps a reserve for the SD card, so
					 * Plasma would start without libraries: not offered there. */
					if (strstr(nx2_menu[menu_sel].cmd, "nx2-plasma") && !strcmp(nx2h_info()->profile, "civ7")) {
						snprintf(menu_msg, sizeof(menu_msg),
							 "%s", nx2_host_warning);
						break;
					}
					menu_on = 0;
					const char *t = nx2_menu[menu_sel].label;
					screen_to_gpu();
					int r = nx2_gfxmode_run(pad, !gl_screen && fb_open ? &fb : NULL, t, nx2_menu[menu_sel].cmd,
								layout, exit_requested);
					if (nx2h_fatal_requested()) {
						result = 0;
						goto leave;
					}
					if (*exit_requested) {
						result = 1;
						goto leave;
					}
					/* A logout or application close leaves this PTY alive. */
					kb_last = 0;
					touch_was = 1;
					HidKeyboardState ks;
					if (hidGetKeyboardStates(&ks, 1) > 0)
						memcpy(kb_prev, ks.keys, sizeof(kb_prev));
					if (r == 0) {
						resumed = t;
						if (nx2_gfxmode_pending(0))
							note("\r\nClosing graphics session in the background.\r\n");
					}
					if (r < 0) {
						menu_on = 1;
						snprintf(menu_msg, sizeof(menu_msg), "Graphics unavailable (see log)");
					}
					ui_dirty = 1;
					break;
				}
				}
			}
			if (down)
				ui_dirty = 1;
		} else {
			if (down & HidNpadButton_Plus) {
				menu_on = 1;
				menu_sel = 0;
				menu_msg[0] = 0;
				ui_dirty = 1;
			}
			if (ses.ended && (down & HidNpadButton_A)) {
				nx2_session_stop(&ses, 500);
				ended_shown = 0;
				start_shell();
			} else if (osk_on) {
				int moved = 0;
				if (repeat(&rup, held & (HidNpadButton_Up | HidNpadButton_StickLUp), down & (HidNpadButton_Up | HidNpadButton_StickLUp), now))
					nx2_osk_move(&osk, 0, -1), moved = 1;
				if (repeat(&rdown, held & (HidNpadButton_Down | HidNpadButton_StickLDown), down & (HidNpadButton_Down | HidNpadButton_StickLDown), now))
					nx2_osk_move(&osk, 0, 1), moved = 1;
				if (repeat(&rleft, held & (HidNpadButton_Left | HidNpadButton_StickLLeft), down & (HidNpadButton_Left | HidNpadButton_StickLLeft), now))
					nx2_osk_move(&osk, -1, 0), moved = 1;
				if (repeat(&rright, held & (HidNpadButton_Right | HidNpadButton_StickLRight), down & (HidNpadButton_Right | HidNpadButton_StickLRight), now))
					nx2_osk_move(&osk, 1, 0), moved = 1;
				if (down & HidNpadButton_A) {
					int r = nx2_osk_press(&osk, vt.app_cursor, out);
					if (r > 0)
						tsend(out, (size_t)r);
					moved = 1;
				}
				if (repeat(&rbs, held & HidNpadButton_B, down & HidNpadButton_B, now))
					tsend(out, nx2_key_bytes(NX2K_BACKSPACE, 0, layout, vt.app_cursor, out));
				if (down & HidNpadButton_X)
					tsend(" ", 1);
				if (down & HidNpadButton_L)
					osk.shift = !osk.shift, moved = 1;
				if (down & HidNpadButton_R)
					osk.sym = !osk.sym, moved = 1;
				if (down & HidNpadButton_Y)
					osk_on = 0, moved = 1;
				if (down & HidNpadButton_ZL)
					tsend("\x03", 1);
				if (down & HidNpadButton_ZR)
					tsend("\x1b", 1);
				if (moved)
					ui_dirty = 1;
			} else {
				if (repeat(&rup, held & (HidNpadButton_Up | HidNpadButton_StickLUp), down & (HidNpadButton_Up | HidNpadButton_StickLUp), now))
					tsend(out, nx2_key_bytes(NX2K_UP, 0, layout, vt.app_cursor, out));
				if (repeat(&rdown, held & (HidNpadButton_Down | HidNpadButton_StickLDown), down & (HidNpadButton_Down | HidNpadButton_StickLDown), now))
					tsend(out, nx2_key_bytes(NX2K_DOWN, 0, layout, vt.app_cursor, out));
				if (repeat(&rleft, held & (HidNpadButton_Left | HidNpadButton_StickLLeft), down & (HidNpadButton_Left | HidNpadButton_StickLLeft), now))
					tsend(out, nx2_key_bytes(NX2K_LEFT, 0, layout, vt.app_cursor, out));
				if (repeat(&rright, held & (HidNpadButton_Right | HidNpadButton_StickLRight), down & (HidNpadButton_Right | HidNpadButton_StickLRight), now))
					tsend(out, nx2_key_bytes(NX2K_RIGHT, 0, layout, vt.app_cursor, out));
				if (down & HidNpadButton_A)
					tsend("\r", 1);
				if (repeat(&rbs, held & HidNpadButton_B, down & HidNpadButton_B, now))
					tsend(out, nx2_key_bytes(NX2K_BACKSPACE, 0, layout, vt.app_cursor, out));
				if (down & HidNpadButton_X)
					tsend("\t", 1);
				if (down & HidNpadButton_Y)
					osk_on = 1, ui_dirty = 1;
				if (down & HidNpadButton_ZL)
					tsend("\x03", 1);
				if (down & HidNpadButton_ZR)
					tsend("\x1b", 1);
				if (down & HidNpadButton_L)
					nx2vt_scroll_view(&vt, ROWS / 2);
				if (down & HidNpadButton_R)
					nx2vt_scroll_view(&vt, -ROWS / 2);
				if (held & HidNpadButton_StickRUp)
					nx2vt_scroll_view(&vt, 1);
				if (held & HidNpadButton_StickRDown)
					nx2vt_scroll_view(&vt, -1);
			}
			keyboard(now);
			touch();
		}

		if (now - blink > 530000000ULL) {
			blink = now;
			cursor_on = !cursor_on;
			ui_dirty = 1;
		}
		if (vt.changes != drawn || ui_dirty) {
			drawn = vt.changes;
			ui_dirty = 0;
			draw(cursor_on, host);   /* waits for a free buffer: paces the loop */
			if (resumed) {
				NX2_OP(GFX, 16216, "terminal redrawn after %s, shell_ended=%d pending=%d",
				       resumed, !!ses.ended, nx2_gfxmode_pending(0));
				resumed = NULL;
			}
		} else {
			svcSleepThread(8000000);
		}
	}
leave:
	if (nx2h_fatal_requested()) {
		/* the screen stays for main.c's message; a dead thread may hold
		 * the log */
		nx2diag_emergency("terminal left after a fatal error");
		return result;
	}
	NX2_OP(SHUTDOWN, 30005, "Terminal: stop shell");
	nx2_session_stop(&ses, *exit_requested ? 500 : 3000);
	nx2vt_free(&vt);
	if (fb_open) {
		framebufferClose(&fb);
		fb_open = 0;
	}
	if (gl_screen) {
		/* surface and context now; the display itself after the guests are
		 * gone (nx2h_gpu_fini in main.c's shutdown) */
		nx2h_gpu_present_close();
		gl_screen = 0;
	}
	NX2_LOGI(BOOT, 2314, "terminal closed (%s)", result ? "HOME" : "menu");
	return result;
}

void nx2_terminal_emergency_close(void)
{
	if (fb_open) {
		framebufferClose(&fb);
		fb_open = 0;
	}
	if (gl_screen) {
		nx2h_gpu_present_close();
		gl_screen = 0;
	}
}

int nx2_terminal_emergency_screen(const char *reason, int interrupted)
{
	/* in the middle of a frame neither screen can be used again */
	if (interrupted && (!gl_screen || nx2h_gpu_present_busy()))
		return -1;
	u32 stride;
	u32 *px = screen_begin(&stride);
	if (!px)
		return -1;
	struct nx2_canvas c = { px, (int)(stride / 4), SW, SH };
	const struct nx2_font *f = &nx2_font_12x22;
	nx2_fill_rect(&c, 0, 0, SW, SH, NX2_BG);
	nx2_fill_rect(&c, 0, 190, SW, 2, 0xd65c3d);
	nx2_draw_text(&c, f, 60, 214, "NX2PC stopped after a fatal error.", 0xffffff, -1);
	char line[96];
	snprintf(line, sizeof(line), "%.90s", reason);
	nx2_draw_text(&c, f, 60, 260, line, 0x9aa3ad, -1);
	nx2_draw_text(&c, f, 60, 320, "Press HOME and close the game (X).", 0xffdd55, -1);
	nx2_draw_text(&c, f, 60, 366, "Log on SD card, NX2Diagnostics/NX2PC", 0x9aa3ad, -1);
	screen_end();
	return 0;
}
