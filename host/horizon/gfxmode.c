/* SPDX-License-Identifier: GPL-2.0-or-later
 * Graphical mode on the console: a real program of the Arch system (KDE
 * Konsole, Kate, Dolphin ...) draws with Qt's linuxfb platform into the
 * guest kernel's /dev/fb0; this loop copies those pixels to the screen and
 * turns USB keyboard, USB mouse and controller into the guest's uinput
 * devices (gfx/). The touchscreen is not needed: the pointer moves with the
 * left stick or a USB mouse. Plus opens the menu; ending the program
 * returns to the terminal, which keeps running.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>
#include <switch2/services/nmouse.h>
#include <lkl.h>

#include "nx2flight.h"
#include "gfx.h"
#include "buttons.h"
#include "frame_pacing.h"
#include "hud.h"
#include "nx2kernel.h"
#include "boot_mouse.h"
#include "gfxmode.h"
#include "kbd_presence.h"
#include "font.h"
#include "keys.h"
#include "nx2diag.h"
#include "nx2prof.h"
#include "nx2host.h"
#include "nx2gpu.h"
#include "nx2hw.h"
#include "osk.h"
#include "render.h"
#include "rt.h"

#define KEY_LEFTCTRL 29
#define KEY_LEFTSHIFT 42
#define KEY_RIGHTALT 100

static struct nx2_osk osk;
#define MENU_ITEMS 4
static int osk_on, menu_on, menu_sel;
static int layout;
static float px = NX2_GFX_W / 2, py = NX2_GFX_H / 2;

/* Pointer speed. 0.4.1 moved the pointer by up to 24 pixels per pass of the
 * loop (every ~4 ms: ~4800 px/s at full deflection, "far too fast" on the
 * console). Now in pixels per second: a radial dead zone, a curve that keeps
 * small deflections slow (exponent 2.2), five speed levels in the Plus menu,
 * kept on the card. A USB mouse is scaled by the same level. */
#define SPEED_FILE "sdmc:/switch/NX2PC/pointer-speed.txt"
static const float speed_levels[] = { 0.5f, 0.75f, 1.0f, 1.4f, 2.0f };
static const char *const speed_names[] = { "very slow", "slow", "medium", "fast", "very fast" };
#define SPEED_N ((int)(sizeof(speed_levels) / sizeof(speed_levels[0])))
static int speed_level = 2, speed_loaded;

static void speed_load(void)
{
	if (speed_loaded)
		return;
	speed_loaded = 1;
	FILE *f = fopen(SPEED_FILE, "r");
	int v;
	if (f && fscanf(f, "%d", &v) == 1 && v >= 0 && v < SPEED_N)
		speed_level = v;
	if (f)
		fclose(f);
}

static void speed_save(void)
{
	FILE *f = fopen(SPEED_FILE, "w");
	if (f) {
		fprintf(f, "%d\n", speed_level);
		fclose(f);
	}
	NX2_LOGI(GFX, 16210, "pointer speed level %d (%s)", speed_level, speed_names[speed_level]);
}

/* stick deflection (-1..1) -> pointer movement in pixels for dt seconds */
static int stick_move(float sx, float sy, float dt)
{
	const float dead = 0.12f, slow = 40.0f, fast = 900.0f, gamma = 2.2f;
	float r = sqrtf(sx * sx + sy * sy);
	if (r <= dead)
		return 0;
	float k = (r > 1.0f ? 1.0f : r - dead) / (1.0f - dead);
	if (k > 1.0f)
		k = 1.0f;
	float v = speed_levels[speed_level] * (slow + (fast - slow) * powf(k, gamma));
	px += sx / r * v * dt;
	py += sy / r * v * dt;
	return 1;
}

/* bytes of the terminal key path (keys.c, osk.c) -> one key with modifiers
 * of the layout the program was started with: search the key that makes
 * the same bytes, so XKB in the guest produces the same character */
static int bytes_to_key(const char *b, size_t n, int *mods)
{
	static const int modsets[] = { 0, NX2KM_SHIFT, NX2KM_ALTGR, NX2KM_SHIFT | NX2KM_ALTGR, NX2KM_CTRL };
	char out[16];
	for (unsigned m = 0; m < sizeof(modsets) / sizeof(modsets[0]); m++)
		for (int u = 4; u < 100; u++) {
			size_t k = nx2_key_bytes(u, modsets[m], layout, 0, out);
			if (k == n && !memcmp(out, b, n)) {
				*mods = modsets[m];
				return nx2_hid_to_linux(u);
			}
		}
	return 0;
}

static void tap(int code, int mods)
{
	if (!code)
		return;
	if (mods & NX2KM_CTRL)
		nx2_input_key(KEY_LEFTCTRL, 1);
	if (mods & NX2KM_SHIFT)
		nx2_input_key(KEY_LEFTSHIFT, 1);
	if (mods & NX2KM_ALTGR)
		nx2_input_key(KEY_RIGHTALT, 1);
	nx2_input_key(code, 1);
	nx2_input_key(code, 0);
	if (mods & NX2KM_ALTGR)
		nx2_input_key(KEY_RIGHTALT, 0);
	if (mods & NX2KM_SHIFT)
		nx2_input_key(KEY_LEFTSHIFT, 0);
	if (mods & NX2KM_CTRL)
		nx2_input_key(KEY_LEFTCTRL, 0);
}

static void send_bytes(const char *b, size_t n)
{
	int mods = 0, code = bytes_to_key(b, n, &mods);
	if (code)
		tap(code, mods);
	else
		NX2_LOGD(INPUT, 16010, "on-screen key without a key code (%zu bytes)", n);
}

/* USB keyboard: every change of the 256-bit key state is a key event, and
 * the proof that there is one (kbd_presence.h). */
static u64 kb_prev[4];
static u64 kb_modifiers;
static struct nx2_kbd_presence kb_presence;
static int kb_detected;
static int last_published_kbd = -1;
static int last_published_mouse = -1;

static void publish_input_flag(const char *path, int val)
{
	lkl_sys_mkdir("/run/nx2linux", 0755);
	int fd = (int)lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	if (fd >= 0) {
		char c[2] = { val ? '1' : '0', '\n' };
		lkl_sys_write(fd, c, 2);
		lkl_sys_close(fd);
	}
}

static void sync_input_state_files(int mouse_conn)
{
	if (kb_detected != last_published_kbd) {
		last_published_kbd = kb_detected;
		publish_input_flag("/run/nx2linux/usb-kbd", kb_detected);
		NX2_LOGI(INPUT, 16020, "USB keyboard state -> %d (modifier word %#llx)", kb_detected,
			 (unsigned long long)kb_modifiers);
	}
	if (mouse_conn != last_published_mouse) {
		last_published_mouse = mouse_conn;
		publish_input_flag("/run/nx2linux/usb-mouse", mouse_conn);
		NX2_LOGI(INPUT, 16021, "USB mouse state -> %d", mouse_conn);
	}
}

static void keyboard(void)
{
	HidKeyboardState ks;
	if (hidGetKeyboardStates(&ks, 1) < 1)
		return;
	uint32_t transitions = 0;
	for (int u = 4; u < 232; u++) {
		int on = (ks.keys[u / 64] >> (u % 64)) & 1, was = (kb_prev[u / 64] >> (u % 64)) & 1;
		if (on != was) {
			nx2_input_key(nx2_hid_to_linux(u), on);
			transitions++;
		}
	}
	kb_modifiers = ks.modifiers;
	int present = nx2_kbd_update(&kb_presence, transitions, nx2h_monotonic_ns());
	if (transitions || present != kb_detected) {
		kb_detected = present;
		nx2h_input_note_usb_kbd(present, transitions);
		sync_input_state_files(last_published_mouse > 0 ? 1 : 0);
	}
	memcpy(kb_prev, ks.keys, sizeof(kb_prev));
}

/* USB mouse: deltas of new samples, buttons, wheel, hot-plug safe */
static u64 mouse_seen;
static u32 mouse_buttons;
static int mouse_connected;
static u64 last_hid_motion;

static struct nx2_buttons buttons;
static void clamp_pointer(void);

static void send_buttons(unsigned target)
{
	static unsigned failed;
	for (unsigned i = 0; i < 3; i++) {
		unsigned mask = 1u << i;
		if (!((buttons.sent ^ target) & mask))
			continue;
		if (nx2_input_button(i, !!(target & mask))) {
			if (!(failed++ % 128))
				NX2_LOGW(INPUT, 16022, "retry pointer button %u", i);
		} else {
			buttons.sent ^= mask;
		}
	}
}

static void cancel_input(void)
{
	nx2_buttons_cancel(&buttons);
	send_buttons(0);
	for (int u = 4; u < 232; u++)
		if ((kb_prev[u / 64] >> (u % 64)) & 1)
			nx2_input_key(nx2_hid_to_linux(u), 0);
	memset(kb_prev, 0, sizeof(kb_prev));
	tap(1, 0);   /* let KWin/Qt cancel a popup or drag */
}

/* Use only the standard mouse, never the merged Joy-Con pointer. Adapt
 * libounce's newest-first samples to the existing single input stream. */
static bool nmouse_ready, nmouse_active;
static HidNmouseHandle nmouse_handle;
static u64 nmouse_probe_at;

static size_t read_mouse(HidMouseState *out, u64 now)
{
	if (!nmouse_ready)
		return hidGetMouseStates(out, 16);
	if (now >= nmouse_probe_at) {
		HidNmouseHandle handle;
		nmouse_probe_at = now + 500000000ULL;
		Result rc = hidGetStandardMouseNmouseHandle(&handle);
		if (R_SUCCEEDED(rc) && (!nmouse_active || handle.handle != nmouse_handle.handle)) {
			nmouse_handle = handle;
			nmouse_active = true;
			mouse_seen = last_hid_motion = 0;
			NX2_LOGI(INPUT, 16029, "Nmouse standard mouse connected");
		} else if (R_FAILED(rc) && nmouse_active) {
			goto disconnected;
		}
	}
	if (!nmouse_active)
		return hidGetMouseStates(out, 16);

	HidNmouseStateWithDelta samples[16];
	size_t n = 0;
	if (R_FAILED(hidGetNmouseStatesWithDelta(nmouse_handle, samples, 16, &n)))
		goto disconnected;
	for (size_t i = 0; i < n; i++) {
		out[i] = (HidMouseState){
			.sampling_number = samples[i].sampling_number,
			.delta_x = samples[i].delta_x, .delta_y = samples[i].delta_y,
			.wheel_delta_y = samples[i].wheel_delta_y,
			.buttons = samples[i].buttons, .attributes = HidMouseAttribute_IsConnected
		};
	}
	return n;

disconnected:
	nmouse_active = false;
	mouse_seen = last_hid_motion = mouse_buttons = 0;
	send_buttons(nx2_buttons_set(&buttons, NX2_MOUSE, 0));
	NX2_LOGI(INPUT, 16029, "Nmouse disconnected, returning to HID/USB");
	return hidGetMouseStates(out, 16);
}

static void mouse(void)
{
	HidMouseState ms[16];
	u64 now = nx2h_monotonic_ns();
	size_t n = read_mouse(ms, now);
	if (nmouse_active && !n)
		return;
	int hid = n && (ms[0].attributes & HidMouseAttribute_IsConnected);
	if (n && ms[0].sampling_number != mouse_seen &&
	    (ms[0].buttons || ms[0].delta_x || ms[0].delta_y || ms[0].wheel_delta_y || ms[0].wheel_delta_x))
		last_hid_motion = now;
	hid |= last_hid_motion && now - last_hid_motion < 5000000000ULL;
	struct nx2_mouse_packet raw[4];
	int count = nx2_boot_mouse_read(raw, hid);
	if (count >= 0) {
		for (int i = 0; i < count; i++) {
			px += raw[i].dx * speed_levels[speed_level];
			py += raw[i].dy * speed_levels[speed_level];
			clamp_pointer();
			nx2_input_pointer((int)px, (int)py);
			if (raw[i].wheel)
				nx2_input_wheel(raw[i].wheel > 0 ? 1 : -1);
			mouse_buttons = raw[i].buttons;
			send_buttons(nx2_buttons_set(&buttons, NX2_MOUSE, mouse_buttons));
		}
		if (count || !mouse_connected) {
			mouse_connected = 1;
			nx2h_input_note_usb_mouse(1, count);
			sync_input_state_files(1);
		}
		return;
	}
	if (!n || (!hid && mouse_buttons)) {
		if (mouse_connected && !hid) {
			mouse_connected = 0;
			nx2h_input_note_usb_mouse(0, 0);
			sync_input_state_files(0);
		}
		mouse_buttons = 0;
		send_buttons(nx2_buttons_set(&buttons, NX2_MOUSE, 0));
		return;
	}
	/* Horizon reports newest first. Process all edges in order, even a
	 * complete click buffered while the display was presenting a frame. */
	if (!mouse_seen || ms[0].sampling_number < mouse_seen) {
		n = 1;
		mouse_seen = 0;
	}
	uint32_t events = 0;
	for (size_t i = n; i-- > 0;) {
		if (ms[i].sampling_number <= mouse_seen)
			continue;
		mouse_seen = ms[i].sampling_number;
		if (ms[i].delta_x || ms[i].delta_y) {
			px += ms[i].delta_x * speed_levels[speed_level];
			py += ms[i].delta_y * speed_levels[speed_level];
			clamp_pointer();
			nx2_input_pointer((int)px, (int)py);
			events++;
		}
		int wheel = ms[i].wheel_delta_y ? ms[i].wheel_delta_y : ms[i].wheel_delta_x;
		if (wheel) {
			nx2_input_wheel(wheel > 0 ? 1 : -1);
			events++;
		}
		if (mouse_buttons != (ms[i].buttons & 7)) {
			mouse_buttons = ms[i].buttons & 7;
			events++;
		}
		send_buttons(nx2_buttons_set(&buttons, NX2_MOUSE, mouse_buttons));
	}
	int conn = hid || events || mouse_buttons;
	if (events || conn != mouse_connected) {
		mouse_connected = conn;
		nx2h_input_note_usb_mouse(conn, events);
		sync_input_state_files(conn);
	}
}

/* Handheld touchscreen: tap/drag maps cleanly to pointer + left click so the
 * Smart Desktop OSK & apps can be tapped directly without interfering with
 * USB mouse or Left Stick when untouched. */
static int touch_down;

static int touch_poll(void)
{
	HidTouchScreenState ts;
	if (hidGetTouchScreenStates(&ts, 1) < 1)
		ts.count = 0;
	if (ts.count > 0) {
		px = (float)ts.touches[0].x;
		py = (float)ts.touches[0].y;
		if (!touch_down) {
			clamp_pointer();
			nx2_input_pointer((int)px, (int)py);
			send_buttons(nx2_buttons_set(&buttons, NX2_TOUCH, 1));
			touch_down = 1;
			nx2h_input_note_touch(1);
		}
		return 1;
	}
	send_buttons(nx2_buttons_set(&buttons, NX2_TOUCH, 0));
	if (touch_down) {
		touch_down = 0;
	}
	return 0;
}

static void clamp_pointer(void)
{
	if (px < 0) px = 0;
	if (py < 0) py = 0;
	if (px > NX2_GFX_W - 1) px = NX2_GFX_W - 1;
	if (py > NX2_GFX_H - 1) py = NX2_GFX_H - 1;
}

static struct nx2_hud hud;
static struct nx2_hud_sample sample;
static uint64_t next_network;
static int content_frame;

static void sample_hud(uint64_t now, int kms, int egl)
{
	int mode = nx2_hud_mode();
	if (mode != hud.mode || now - hud.since >= 2000000000ULL) {
		next_network = 0;
		for (int i = 0; i < 8; i++)
			sample.per_core[i] = -1;
	}
	if (!nx2_hud_due(&hud, mode, now))
		return;
	sample.uptime_s = nx2k_mono_ns() / 1000000000ULL;
	if (mode >= HUD_STANDARD) {
		struct nx2h_stats st;
		nx2h_stats(&st);
		sample.used = st.mem_used;
		sample.available = st.mem_free;
		sample.cpu = nx2h_hud_cpu(now, mode == HUD_EXTENDED ? sample.per_core : NULL);
	}
	if (mode == HUD_EXTENDED) {
		sample.kms = kms;
		sample.egl = egl;
		sample.cores = nx2h_info()->cores;
		sample.threads = nx2_live_counts(&sample.processes);
		sample.audio_hz = nx2h_hud_audio();
		if (now >= next_network) {
			sample.network = nx2h_hud_network();
			next_network = now + 5000000000ULL;
		}
	}
	nx2_hud_update(&hud, &sample, now);
}

/* fb NULL: the screen is OunceVK's EGL surface (terminal.c screen_to_gpu):
 * the frame is composed in its pixel buffer and presented through the GPU. */
static void blit(Framebuffer *fb, const char *title, const char *status, int show_help)
{
	u32 stride = NX2_GFX_W * sizeof(u32);
	u64 started = nx2h_monotonic_ns();
	u32 *dst = fb ? framebufferBegin(fb, &stride) : nx2h_gpu_present_pixels();
	u64 acquired = nx2h_monotonic_ns();
	if (!dst || stride < NX2_GFX_W * sizeof(*dst)) {
		if (dst && fb)
			framebufferEnd(fb);
		return;
	}
	struct nx2_canvas c = { dst, (int)(stride / 4), NX2_GFX_W, NX2_GFX_H };
	/* KMS primary plane at its position + KWin's cursor plane, or fb0 */
	if (nx2_gfx_compose(dst, stride / 4, 1) < 0)
		nx2_fill_rect(&c, 0, 0, NX2_GFX_W, NX2_GFX_H, 0x101214);
	if (hud.mode && content_frame)
		nx2_hud_frame(&hud, started, nx2h_monotonic_ns() - acquired);
	nx2_hud_draw(&hud, &c, show_help ? 36 : 8);
	hud.dirty = 0;
	if (status && *status) {
		nx2_shade_rect(&c, 0, NX2_GFX_H / 2 - 40, NX2_GFX_W, 80, 0x000000, 190);
		nx2_draw_text(&c, &nx2_font_12x22, 40, NX2_GFX_H / 2 - 11, status, 0xffffff, -1);
	}
	if (show_help) {
		char h[200];
		snprintf(h, sizeof(h), "%s · Move: L stick/mouse  A/B: Click/right  X: Enter  Y: Keyboard  +: Menu",
			 title);
		nx2_shade_rect(&c, 0, 0, NX2_GFX_W, 30, 0x000000, 170);
		nx2_draw_text(&c, &nx2_font_12x22, 10, 4, h, 0xe8eaed, -1);
	}
	if (osk_on)
		nx2_osk_draw(&osk, &c, &nx2_font_12x22);
	if (menu_on) {
		static const char *const hud_names[HUD_MODES] = { "Off", "Mini", "Standard", "Extended" };
		char speed_item[64], hud_item[64];
		snprintf(speed_item, sizeof(speed_item), "Pointer speed: %s  (\xe2\x86\x90 \xe2\x86\x92)", speed_names[speed_level]);
		snprintf(hud_item, sizeof(hud_item), "Performance overlay: %s  (\xe2\x86\x90 \xe2\x86\x92)", hud_names[nx2_hud_mode()]);
		const char *items[MENU_ITEMS] = { "Resume application", "Close application", speed_item, hud_item };
		int w = 640, h = 64 + MENU_ITEMS * 40 + 50, x = (NX2_GFX_W - w) / 2, y = (NX2_GFX_H - h) / 2;
		nx2_shade_rect(&c, 0, 0, NX2_GFX_W, NX2_GFX_H, 0x000000, 140);
		nx2_fill_rect(&c, x, y, w, h, 0x1b1f26);
		nx2_fill_rect(&c, x, y, w, 2, 0x3d7ad6);
		nx2_draw_text(&c, &nx2_font_12x22, x + 24, y + 18, title, 0xffffff, -1);
		for (int i = 0; i < MENU_ITEMS; i++) {
			int iy = y + 60 + i * 40;
			if (i == menu_sel)
				nx2_fill_rect(&c, x + 12, iy - 6, w - 24, 34, 0x3d7ad6);
			nx2_draw_text(&c, &nx2_font_12x22, x + 28, iy, items[i], 0xe8eaed, -1);
		}
		nx2_draw_text(&c, &nx2_font_12x22, x + 28, y + 60 + MENU_ITEMS * 40 + 8, "A: Select   B: Back   \xe2\x86\x90 \xe2\x86\x92: Change", 0x9aa3ad, -1);
	}
	u64 composed = nx2h_monotonic_ns();
	if (fb) {
		framebufferEnd(fb);
	} else {
		nx2flight(NX2F_FRAME, 0, 1);
		nx2h_gpu_present();
		nx2flight(NX2F_FRAME, 0, 0);
	}
	u64 ended = nx2h_monotonic_ns();
	if (ended - started > 250000000ULL)
		NX2_LOGW(GFX, 16210, "long frame acquire=%llu compose=%llu present=%llu ms focus=%d",
			 (acquired-started)/1000000ULL, (composed-acquired)/1000000ULL,
			 (ended-composed)/1000000ULL, (int)appletGetFocusState());
}

/* Only the main thread touches the display. A slow guest must neither
 * force a host shutdown nor lose its mappings to the next GUI session. */
static long pending_pid;
static u64 next_poll;

int nx2_gfxmode_pending(int drained)
{
	if (!pending_pid)
		return 0;
	if (!drained) {
		u64 now = nx2h_monotonic_ns();
		if (now < next_poll)
			return 1;
		next_poll = now + 250000000ULL;
		nx2_reap_orphans();
		if (nx2_signal_session((int)pending_pid, 0) || nx2_session_pending((int)pending_pid) ||
		    nx2_gfx_running(pending_pid, NULL))
			return 1;
	}
	nx2_gfx_close();
	NX2_OP(GFX, 16215, "session %ld: deferred close complete", pending_pid);
	pending_pid = 0;
	return 0;
}

int nx2_gfxmode_run(PadState *pad, Framebuffer *fb, const char *title, const char *command, int kb_layout,
		    int *exit_requested)
{
	layout = kb_layout;
	char status[200] = "";
	NX2_OP(GFX, 16200, "Graphics: display and input");
	if (nx2_gfx_open()) {
		NX2_LOGE(GFX, 16201, "graphical mode: no display/input devices");
		return -1;
	}
	s32 orig_prio = 0x2C;
	int boosted_prio = R_SUCCEEDED(svcGetThreadPriority(&orig_prio, CUR_THREAD_HANDLE)) && orig_prio > 0x2B &&
			   R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2B));
	nx2_boot_mouse_close();
	last_hid_motion = 0;
	hidInitializeMouse();
	if (!nmouse_ready) {
		Result rc = hidInitializeNmouse(NULL, 0, NX2_GFX_W, NX2_GFX_H, HidNmousePointerType_Default);
		nmouse_ready = R_SUCCEEDED(rc);
		NX2_LOGI(INPUT, 16028, "hidInitializeNmouse rc=%#x", rc);
	}
	nmouse_active = false;
	nmouse_probe_at = 0;
	hidInitializeKeyboard();
	hidInitializeTouchScreen();
	memset(kb_prev, 0, sizeof(kb_prev));
	kb_detected = 0;
	buttons = (struct nx2_buttons){0};
	mouse_seen = 0;
	mouse_buttons = 0;
	mouse_connected = 0;
	last_hid_motion = 0;
	touch_down = 0;
	last_published_kbd = -1;
	last_published_mouse = -1;
	{
		/* a keyboard used in an earlier graphical session still counts */
		kb_detected = nx2_kbd_update(&kb_presence, 0, nx2h_monotonic_ns());
		HidKeyboardState ks0;
		if (hidGetKeyboardStates(&ks0, 1) >= 1) {
			memcpy(kb_prev, ks0.keys, sizeof(kb_prev));
			kb_modifiers = ks0.modifiers;
		}
		HidMouseState ms0;
		if (hidGetMouseStates(&ms0, 1) >= 1 && (ms0.attributes & HidMouseAttribute_IsConnected))
			mouse_connected = 1;
		nx2h_input_note_usb_mouse(mouse_connected, 0);
		sync_input_state_files(mouse_connected);
	}
	nx2_osk_init(&osk);
	nx2_osk_layout(&osk, NX2_GFX_W, NX2_GFX_H);
	osk_on = menu_on = menu_sel = 0;
	int logfd = (int)lkl_sys_open("/tmp/nx2-graphics.log", LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC | LKL_O_CLOEXEC, 0644);
	NX2_OP(GFX, 16202, "Graphics: launch program");
	long pid = nx2_gfx_launch(command, layout == NX2_LAYOUT_DE ? "de" : "us", logfd);
	if (logfd >= 0)
		lkl_sys_close(logfd);
	if (pid < 0)
		snprintf(status, sizeof(status), "%s failed to start (%ld). B: Terminal", title, pid);
	else
		snprintf(status, sizeof(status), "%s starting ...", title);
	px = NX2_GFX_W / 2;
	py = NX2_GFX_H / 2;
	nx2_input_pointer((int)px, (int)py);

	speed_load();
	nx2_hud_control(HUD_QUERY);
	hud = (struct nx2_hud){0};
	sample = (struct nx2_hud_sample){0};
	nx2prof_mark("gfxmode_launch", -1, title);
	u64 t0 = nx2h_monotonic_ns(), last_wheel = 0, last_res = t0, last_prof = t0, last_stick = t0;
	uint64_t next_blit = 0;
	int first_pic_marked = 0;
	unsigned long last_kms_seq = ~0UL;
	int last_overlay_sig = -1;
	int plasma = strstr(command, "nx2-plasma.sh") != NULL;
	int running = pid > 0, result = 0, st = 0;
	u64 dpad_prev = 0;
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
		if (running && !nx2_gfx_running(pid, &st)) {
			running = 0;
			if (plasma)
				break;
			snprintf(status, sizeof(status), "%s exited (%d). A/B: Terminal. Log: /tmp/nx2-graphics.log",
				 title, (st >> 8) & 0xff);
		}
		nx2_reap_orphans();
		nx2_reap_threads();
		/* "starting ..." disappears once the program has drawn something */
		if (running && !first_pic_marked && nx2_gfx_has_picture()) {
			first_pic_marked = 1;
			sample.first = 1;
			sample.first_ms = (now - t0) / 1000000ULL;
			nx2prof_mark("first_picture", (int64_t)((now - t0) / 1000000ULL), title);
			nx2_prof_collect_now();
		}
		if (running && status[0] && now - t0 > 2000000000ULL && nx2_gfx_has_picture())
			status[0] = 0;
		if (now - last_prof > 5000000000ULL) {
			last_prof = now;
			nx2_prof_collect_now();
			struct nx2h_stats mem;
			struct nx2_mn_stats pool;
			nx2h_stats(&mem);
			nx2_mn_stats(&pool);
			unsigned long seq = 0;
			int source = nx2_gfx_scanout_state(&seq);
			NX2_LOGI(GFX, 16217, "pid=%ld source=%d seq=%lu free_mib=%llu enomem=%llu threads=%d active=%u parked=%u workers=%u",
				 pid, source, seq, (unsigned long long)(mem.mem_free >> 20),
				 (unsigned long long)mem.failures_enomem, mem.threads,
				 pool.active_guest, pool.parked_now, pool.pool_workers);
			struct nx2_input_status is_live;
			if (nx2h_input_status(&is_live) == 0) {
				/* a host that may open usb:hs knows it for certain */
				if (!is_live.usbhs_rc) {
					kb_presence.present = kb_detected = !!is_live.usb_kbd_present;
					kb_presence.last_key = now;
				}
				sync_input_state_files(is_live.usb_mouse_present);
				NX2_LOGI(INPUT, 16027, "%s mouse_events=%u kbd_events=%u touch=%u",
					 is_live.note, is_live.usb_mouse_events, is_live.usb_kbd_events, is_live.touch_events);
			}
			/* Avoid synchronous SD fsync() stalling the 60 Hz scanout loop every 5s. */
			nx2diag_flush(0);
		}
		if (now - last_res > 30000000000ULL) {
			last_res = now;
			nx2h_report("graphics");
			nx2_dump_memory("graphics", 40);   /* which programs use the memory */
		}

		padUpdate(pad);
		u64 down = padGetButtonsDown(pad), held = padGetButtons(pad);
		int moved = 0;
		if (menu_on) {
			send_buttons(0);
			if (down & (HidNpadButton_Up | HidNpadButton_StickLUp))
				menu_sel = (menu_sel + MENU_ITEMS - 1) % MENU_ITEMS;
			if (down & (HidNpadButton_Down | HidNpadButton_StickLDown))
				menu_sel = (menu_sel + 1) % MENU_ITEMS;
			if (menu_sel == 3 && (down & (HidNpadButton_Left | HidNpadButton_StickLLeft | HidNpadButton_Right |
						     HidNpadButton_StickLRight | HidNpadButton_A))) {
				int m = nx2_hud_mode();
				m = (down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) ? (m + HUD_MODES - 1) % HUD_MODES
											: (m + 1) % HUD_MODES;
				nx2_hud_control((uint64_t)m);
				down &= ~(u64)HidNpadButton_A;   /* A changed the mode, the menu stays open */
			}
			if (down & (HidNpadButton_B | HidNpadButton_Plus))
				menu_on = 0;
			if (menu_sel == 2 && (down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) && speed_level > 0) {
				speed_level--;
				speed_save();
			}
			if (menu_sel == 2 && (down & (HidNpadButton_Right | HidNpadButton_StickLRight | HidNpadButton_A))) {
				speed_level = (down & HidNpadButton_A) ? (speed_level + 1) % SPEED_N
								     : (speed_level < SPEED_N - 1 ? speed_level + 1 : speed_level);
				speed_save();
			} else if (down & HidNpadButton_A) {
				menu_on = 0;
				if (menu_sel == 1) {
					result = 0;
					break;
				}
			}
		} else if (!running) {
			if (down & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Plus))
				break;
		} else if (down & HidNpadButton_Plus) {
			menu_on = 1;
			menu_sel = 0;
			cancel_input();
			mouse_seen = 0;
		} else if (osk_on) {
			if (down & (HidNpadButton_Up | HidNpadButton_StickLUp)) nx2_osk_move(&osk, 0, -1);
			if (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) nx2_osk_move(&osk, 0, 1);
			if (down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) nx2_osk_move(&osk, -1, 0);
			if (down & (HidNpadButton_Right | HidNpadButton_StickLRight)) nx2_osk_move(&osk, 1, 0);
			if (down & HidNpadButton_A) {
				char out[16];
				int r = nx2_osk_press(&osk, 0, out);
				if (r > 0)
					send_bytes(out, (size_t)r);
			}
			if (down & HidNpadButton_B) tap(14 /* KEY_BACKSPACE */, 0);
			if (down & HidNpadButton_X) tap(57 /* KEY_SPACE */, 0);
			if (down & HidNpadButton_L) osk.shift = !osk.shift;
			if (down & HidNpadButton_R) osk.sym = !osk.sym;
			if (down & HidNpadButton_Y) osk_on = 0;
			if (down & HidNpadButton_ZR) tap(1 /* KEY_ESC */, 0);
		} else {
			/* pointer: left stick, pixels per second (stick_move) */
			HidAnalogStickState ls = padGetStickPos(pad, 0);
			float dt = (float)(now - last_stick) / 1e9f;
			if (dt > 0.05f)
				dt = 0.05f;
			moved |= stick_move(ls.x / 32767.0f, -ls.y / 32767.0f, dt);
			/* right stick: wheel */
			HidAnalogStickState rs = padGetStickPos(pad, 1);
			if ((rs.y > 16000 || rs.y < -16000) && now - last_wheel > 120000000ULL) {
				nx2_input_wheel(rs.y > 0 ? 1 : -1);
				last_wheel = now;
			}
			int a = !!(held & HidNpadButton_A), b = !!(held & HidNpadButton_B);
			if (moved) {
				clamp_pointer();
				nx2_input_pointer((int)px, (int)py);
				moved = 0;
			}
			send_buttons(nx2_buttons_set(&buttons, NX2_PAD, a | (b << 1)));
			/* d-pad: arrow keys (held = held: the program repeats) */
			static const struct { u64 bit; int code; } arrows[] = {
				{ HidNpadButton_Up, 103 }, { HidNpadButton_Down, 108 }, { HidNpadButton_Left, 105 }, { HidNpadButton_Right, 106 },
			};
			u64 dpad = held & (HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left | HidNpadButton_Right);
			for (int i = 0; i < 4; i++)
				if ((dpad ^ dpad_prev) & arrows[i].bit)
					nx2_input_key(arrows[i].code, !!(dpad & arrows[i].bit));
			dpad_prev = dpad;
			if (down & HidNpadButton_X) tap(28 /* KEY_ENTER */, 0);
			if (down & HidNpadButton_Y) {
				nx2_buttons_cancel(&buttons);
				send_buttons(0);
				osk_on = 1;
			}
			if (down & HidNpadButton_L) tap(14 /* KEY_BACKSPACE */, 0);
			if (down & HidNpadButton_R) tap(15 /* KEY_TAB */, 0);
			if (down & HidNpadButton_ZL) tap(1 /* KEY_ESC */, 0);
			if (down & HidNpadButton_ZR) tap(46 /* KEY_C */, NX2KM_CTRL);
			if (down & HidNpadButton_Minus) tap(15, NX2KM_SHIFT);
		}
		if (menu_on || osk_on) {
			if (dpad_prev)
				for (int key = 103; key <= 108; key++)
					if (key != 104 && key != 107)
						nx2_input_key(key, 0);
			dpad_prev = 0;
			buttons.blocked[NX2_PAD] = 7;
		}
		if (running && !menu_on) {
			keyboard();
			mouse();
			moved |= touch_poll();
		}
		last_stick = now;
		if (moved) {
			clamp_pointer();
			nx2_input_pointer((int)px, (int)py);
		}
		/* Up to 60 FPS with KMS dirty-checking: skip redundant copies on idle KMS frames
		 * while keeping input polling responsive (2 ms idle sleep). */
		int show_help = now - t0 < 8000000000ULL;
		int overlay_sig = (menu_on ? 1 : 0) | ((menu_sel & 3) << 1) | (nx2_hud_mode() << 24) | ((speed_level & 7) << 3) |
				  (osk_on ? (1 << 6) : 0) | (show_help ? (1 << 7) : 0) |
				  (status[0] ? (1 << 8) : 0) | ((osk.row & 15) << 9) | ((osk.col & 31) << 13) |
				  ((osk.shift ? 1 : 0) << 18) | ((osk.sym ? 1 : 0) << 19) |
				  ((osk.ctrl ? 1 : 0) << 20) | ((osk.alt ? 1 : 0) << 21) | ((osk.caps ? 1 : 0) << 22);
		unsigned long cur_seq = 0;
		int src_mode = nx2_gfx_scanout_state(&cur_seq);
		int need_blit = (src_mode != 1) || (cur_seq != last_kms_seq) || (overlay_sig != last_overlay_sig);
		if (hud.mode || nx2_hud_mode()) {
			sample_hud(now, src_mode == 1, !fb);
			content_frame = src_mode != 1 || cur_seq != last_kms_seq;
		}
		need_blit |= hud.dirty;
		uint64_t wait_ns = nx2_blit_wait(&next_blit, nx2h_monotonic_ns(), need_blit);
		if (!wait_ns) {
			last_kms_seq = cur_seq;
			last_overlay_sig = overlay_sig;
			u64 tb0 = nx2h_monotonic_ns();
			blit(fb, title, status, show_help);
			u64 blit_us = (nx2h_monotonic_ns() - tb0) / 1000ULL;
			if (blit_us >= 25000ULL)
				nx2prof_note_wait("gfx_blit_frame", blit_us);
		} else {
			svcSleepThread((s64)wait_ns);
		}
	}
	if (boosted_prio)
		svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)orig_prio);
	if (nx2h_fatal_requested())
		return 0;   /* main.c: neither the kernel nor the log is safe to use */
	if (nmouse_ready) {
		Result rc = hidFinalizeNmouse();
		if (R_SUCCEEDED(rc))
			nmouse_ready = false;
		else
			NX2_LOGW(INPUT, 16028, "hidFinalizeNmouse rc=%#x", rc);
		nmouse_active = false;
		nx2h_input_note_usb_mouse(0, 0);
	}
	cancel_input();
	nx2_boot_mouse_close();
	if (pid > 0) {
		NX2_OP(GFX, 16203, "Graphics: close program");
		/* closed from the HOME menu: 15 s for everything */
		if (nx2_gfx_stop(pid, *exit_requested ? 1500 : 3000, nx2h_exit_left(*exit_requested ? 5000 : 13000))) {
			/* Keep display mappings while remaining guests drain. */
			pending_pid = pid;
			next_poll = 0;
			NX2_OP(GFX, 16214, "session %ld: keep mappings pending cleanup", pid);
			return result;
		}
	}
	nx2_gfx_close();
	NX2_LOGI(GFX, 16204, "graphical mode \"%s\" left (%s)", title, result ? "HOME" : "terminal");
	return result;
}
