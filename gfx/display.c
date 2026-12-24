/* SPDX-License-Identifier: GPL-2.0-or-later
 * Display and programs for the graphical mode: the guest kernel's vfb
 * (/dev/fb0) is mapped by Qt's linuxfb platform; the runtime makes that
 * MAP_SHARED mapping one shared object per inode, and the host reads the
 * same object to put the pixels on the screen. Input devices come from
 * uinput (input.c); udev records under /run/udev/data make libinput (Qt
 * now, KWin later) accept them, as udevd would.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <lkl.h>

#include "gfx.h"
#include "rt.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "nx2kernel.h"

struct fb_var { uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset, bits_per_pixel, grayscale;
		uint32_t red[3], green[3], blue[3], transp[3]; uint32_t rest[24]; };

static int fb = -1;
static uint32_t *pixels;

static void put_file(const char *path, const char *text)
{
	int fd = (int)lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC | LKL_O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	lkl_sys_write(fd, text, strlen(text));
	lkl_sys_close(fd);
}

/* the udev record of /dev/input/eventN (what udevd's input_id would store) */
static void udev_record(const char *node, const char *kind)
{
	const char *ev = strrchr(node, '/');
	if (!ev || !ev[1])
		return;
	char path[128], dev[32] = "";
	snprintf(path, sizeof(path), "/sys/class/input/%s/dev", ev + 1);
	int fd = (int)lkl_sys_open(path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	long n = fd >= 0 ? lkl_sys_read(fd, dev, sizeof(dev) - 1) : -1;
	if (fd >= 0)
		lkl_sys_close(fd);
	if (n <= 0)
		return;
	dev[n] = 0;
	dev[strcspn(dev, "\n")] = 0;
	lkl_sys_mkdir("/run/udev", 0755);
	lkl_sys_mkdir("/run/udev/data", 0755);
	char rec[256];
	snprintf(rec, sizeof(rec), "I:1\nE:ID_INPUT=1\n%sG:seat\nQ:seat\nV:1\n", kind);
	snprintf(path, sizeof(path), "/run/udev/data/c%s", dev);
	put_file(path, rec);
	NX2_LOGI(INPUT, 16002, "udev record %s for %s", path, node);
}

/* ---- the vblank of the guest's display: the real screen's refresh ---- */
static nx2h_thread_t refresh_thread;
static volatile int refresh_run;

static void refresh_loop(void *arg)
{
	(void)arg;
	while (__atomic_load_n(&refresh_run, __ATOMIC_ACQUIRE)) {
		nx2h_vsync_wait();
		nx2k_vblank();
	}
	nx2h_vsync_close();
}

static void refresh_start(void)
{
	if (refresh_run)
		return;
	refresh_run = 1;
	if (nx2h_thread_create(&refresh_thread, refresh_loop, NULL, NULL, 128 * 1024, -1)) {
		refresh_run = 0;
		NX2_LOGE(GFX, 16121, "no thread for the display's refresh: KWin gets no page flips");
	}
}

static void refresh_stop(void)
{
	if (!refresh_run)
		return;
	__atomic_store_n(&refresh_run, 0, __ATOMIC_RELEASE);
	nx2h_thread_join(refresh_thread);
}

int nx2_gfx_open(void)
{
	if (fb < 0) {
		fb = (int)lkl_sys_open("/dev/fb0", LKL_O_RDWR | LKL_O_CLOEXEC, 0);
		struct fb_var var;
		memset(&var, 0, sizeof(var));
		if (fb < 0 || lkl_sys_ioctl(fb, 0x4600 /* FBIOGET_VSCREENINFO */, (long)&var) ||
		    var.xres != NX2_GFX_W || var.yres != NX2_GFX_H || var.bits_per_pixel != 32) {
			NX2_LOGE(GFX, 16100, "/dev/fb0: fd %d, %ux%u %u bpp (want %dx%d 32)", fb, var.xres, var.yres,
				 var.bits_per_pixel, NX2_GFX_W, NX2_GFX_H);
			if (fb >= 0)
				lkl_sys_close(fb);
			fb = -1;
			return -1;
		}
		pixels = nx2_shared_get(fb, (uint64_t)NX2_GFX_W * NX2_GFX_H * 4);
		if (!pixels) {
			lkl_sys_close(fb);
			fb = -1;
			return -1;
		}
		NX2_LOGI(GFX, 16101, "/dev/fb0 %ux%u 32 bpp, pixels at %p", var.xres, var.yres, (void *)pixels);
	}
	if (nx2_input_open()) {
		nx2_gfx_close();
		return -1;
	}
	udev_record(nx2_input_keyboard_node(), "E:ID_INPUT_KEY=1\nE:ID_INPUT_KEYBOARD=1\n");
	udev_record(nx2_input_pointer_node(), "E:ID_INPUT_MOUSE=1\n");
	refresh_start();
	/* the KMS device for KWin (nx2drm): seat0's graphics card */
	struct lkl_stat st;
	if (!lkl_sys_stat("/dev/dri/card0", &st)) {
		lkl_sys_mkdir("/run/udev", 0755);
		lkl_sys_mkdir("/run/udev/data", 0755);
		put_file("/run/udev/data/c226:0", "I:1\nE:ID_SEAT=seat0\nE:ID_FOR_SEAT=drm-platform-nx2drm\n"
			 "G:seat\nG:master-of-seat\nQ:seat\nQ:master-of-seat\nV:1\n");
	}
	return 0;
}

/* the KMS cursor (ARGB8888, premultiplied as KWin draws it) over a copy of
 * the picture in XRGB order: dst has pitch dst_px pixels */
static void draw_cursor(struct nx2k_scanout so, uint32_t *dst, unsigned dst_px, int rgba_out)
{
	if (!so.cur)
		return;
	for (unsigned y = 0; y < so.cur_h; y++) {
		int dy = so.cur_y + (int)y;
		if (dy < 0 || dy >= NX2_GFX_H)
			continue;
		const uint32_t *src = (const uint32_t *)((const char *)so.cur + (size_t)y * so.cur_pitch);
		for (unsigned x = 0; x < so.cur_w; x++) {
			int dx = so.cur_x + (int)x;
			uint32_t c = src[x], a = c >> 24;
			if (dx < 0 || dx >= NX2_GFX_W || !a)
				continue;
			uint32_t *d = dst + (size_t)dy * dst_px + dx, o = *d, r, g, b;
			uint32_t orr = rgba_out ? (o & 0xff) : (o >> 16 & 0xff), og = o >> 8 & 0xff,
				 ob = rgba_out ? (o >> 16 & 0xff) : (o & 0xff);
			r = (c >> 16 & 0xff) + orr * (255 - a) / 255;
			g = (c >> 8 & 0xff) + og * (255 - a) / 255;
			b = (c & 0xff) + ob * (255 - a) / 255;
			if (r > 255) r = 255;
			if (g > 255) g = 255;
			if (b > 255) b = 255;
			*d = rgba_out ? (0xff000000u | b << 16 | g << 8 | r) : (r << 16 | g << 8 | b);
		}
	}
}

static inline uint32_t out_px(uint32_t v, int rgba_out)
{
	/* XRGB8888 -> memory R, G, B, A (libnx) */
	return rgba_out ? 0xff000000u | (v & 0xff) << 16 | (v & 0xff00) | (v >> 16 & 0xff) : v & 0xffffff;
}

static inline void copy_row_px(uint32_t *dst, const uint32_t *src, int n, int rgba_out)
{
	int x = 0;
#if defined(__aarch64__)
	if (rgba_out) {
		const uint8x16_t opaque = vdupq_n_u8(0xff);
		for (; x + 16 <= n; x += 16) {
			/* Little-endian XRGB8888 bytes: [0]=B, [1]=G, [2]=R, [3]=X -> [0]=R, [1]=G, [2]=B, [3]=0xff */
			uint8x16x4_t p = vld4q_u8((const uint8_t *)(src + x));
			uint8x16_t b = p.val[0];
			p.val[0] = p.val[2];
			p.val[2] = b;
			p.val[3] = opaque;
			vst4q_u8((uint8_t *)(dst + x), p);
		}
	} else {
		const uint32x4_t mask = vdupq_n_u32(0x00ffffffu);
		for (; x + 16 <= n; x += 16) {
			vst1q_u32(dst + x + 0, vandq_u32(vld1q_u32(src + x + 0), mask));
			vst1q_u32(dst + x + 4, vandq_u32(vld1q_u32(src + x + 4), mask));
			vst1q_u32(dst + x + 8, vandq_u32(vld1q_u32(src + x + 8), mask));
			vst1q_u32(dst + x + 12, vandq_u32(vld1q_u32(src + x + 12), mask));
		}
	}
#endif
	for (; x < n; x++)
		dst[x] = out_px(src[x], rgba_out);
}

int nx2_gfx_scanout_state(unsigned long *seq)
{
	struct nx2k_scanout so;
	nx2k_scanout_acquire(&so);
	int kms = so.vaddr != NULL;
	unsigned long s = so.seq;
	nx2k_scanout_release();
	if (seq)
		*seq = s;
	if (kms)
		return 1;
	return pixels ? 0 : -1;
}

int nx2_gfx_compose(uint32_t *dst, unsigned dst_px, int rgba_out)
{
	struct nx2k_scanout so;
	nx2k_scanout_acquire(&so);
	const uint32_t black = rgba_out ? 0xff000000u : 0;
	if (so.vaddr) {
		/* the visible part of the primary plane, clipped to the screen */
		int x0 = so.x < 0 ? 0 : so.x, y0 = so.y < 0 ? 0 : so.y;
		int x1 = so.x + (int)so.width, y1 = so.y + (int)so.height;
		if (x1 > NX2_GFX_W)
			x1 = NX2_GFX_W;
		if (y1 > NX2_GFX_H)
			y1 = NX2_GFX_H;
		for (int y = 0; y < NX2_GFX_H; y++) {
			uint32_t *d = dst + (size_t)y * dst_px;
			if (y < y0 || y >= y1 || x0 >= x1) {
				for (int x = 0; x < NX2_GFX_W; x++)
					d[x] = black;
				continue;
			}
			const uint32_t *s = (const uint32_t *)((const char *)so.vaddr + (size_t)(y - so.y) * so.pitch);
			for (int x = 0; x < x0; x++)
				d[x] = black;
			copy_row_px(d + x0, s + (x0 - so.x), x1 - x0, rgba_out);
			for (int x = x1; x < NX2_GFX_W; x++)
				d[x] = black;
		}
		draw_cursor(so, dst, dst_px, rgba_out);
		nx2k_scanout_release();
		return 1;
	}
	nx2k_scanout_release();
	if (!pixels)
		return -1;
	for (int y = 0; y < NX2_GFX_H; y++) {
		const uint32_t *s = pixels + (size_t)y * NX2_GFX_W;
		uint32_t *d = dst + (size_t)y * dst_px;
		copy_row_px(d, s, NX2_GFX_W, rgba_out);
	}
	return 0;
}

int nx2_gfx_has_picture(void)
{
	struct nx2k_scanout so;
	nx2k_scanout_acquire(&so);
	int kms = so.vaddr != NULL;
	nx2k_scanout_release();
	if (kms)
		return 1;
	const uint32_t *s = pixels;
	return s && (s[0] | s[(size_t)NX2_GFX_W * (NX2_GFX_H / 2) + NX2_GFX_W / 2] |
		     s[(size_t)NX2_GFX_W * (NX2_GFX_H - 1) + NX2_GFX_W - 1]) != 0;
}

long nx2_gfx_launch(const char *command, const char *xkb_layout, int out_fd)
{
	char cmd[768], layout[48];
	/* nx2-session-pre.sh, sourced (no process of its own): runs nx2-caches.sh
	 * (caches pacman's hooks would have built: MIME, GSettings, icons, fonts)
	 * only when its stamp is old, and writes the session bus policy for
	 * services switched off in the user's settings (splash screen,
	 * accessibility bus) - before dbus-run-session starts that bus */
	/* ulimit -s 2048: glibc gives every thread a stack of RLIMIT_STACK
	 * (8 MiB); NX2PC backs writable memory at once (no page faults), so a
	 * Plasma session with ~70 threads held ~560 MiB of stacks (sandbox
	 * 0.5.0: 3970 of 4121 MiB used). 2 MiB per thread; main stacks stay 8 MiB. */
	snprintf(cmd, sizeof(cmd), ". /usr/lib/nx2linux/nx2-session-pre.sh; ulimit -s 2048; exec dbus-run-session -- %s",
		 command);
	snprintf(layout, sizeof(layout), "XKB_DEFAULT_LAYOUT=%s", xkb_layout && *xkb_layout ? xkb_layout : "us");
	/* MALLOC_ARENA_MAX=2: glibc reserves 128 MiB of address space for every
	 * further malloc arena (up to 8 per core and process), and NX2PC keeps
	 * such PROT_NONE reservations in the 16 GiB image window (only there can
	 * they become RW memory at a fixed address later). A Plasma session with
	 * its many threaded processes used the window up (sandbox 0.5.0: 10 523
	 * "no image address range" refusals, plasmashell could not load its
	 * libraries). Two arenas per process: threads share them, memory use
	 * drops too. */
	char *envp[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "LANG=en_US.UTF-8", "USER=root",
			 "MALLOC_ARENA_MAX=2",
			 "LOGNAME=root", "SHELL=/usr/bin/bash", "TERM=xterm-256color", "XDG_RUNTIME_DIR=/run/user/0",
			 "QT_QPA_PLATFORM=linuxfb:fb=/dev/fb0", "QT_QUICK_BACKEND=software", "QT_QPA_FB_FORCE_FULLSCREEN=1",
			 /* KDE's platform theme (plasma-integration): Breeze style and the
			  * color scheme of kdeglobals (Breeze Dark, rootfs-build/overlay/etc/xdg);
			  * linuxfb itself names no theme, so 0.4.1 showed Qt's light default */
			 "QT_QPA_PLATFORMTHEME=kde",
			 /* no desktop portal: Qt registered with it and D-Bus started
			  * xdg-desktop-portal for every program (hardware 0.4.1: one more
			  * process with ~40 libraries while System Settings started) */
			 "QT_NO_XDG_DESKTOP_PORTAL=1",
			 "KDE_FULL_SESSION=false", "XDG_CURRENT_DESKTOP=KDE", "XDG_SEAT=seat0", layout, NULL };
	/* Start away from the terminal's controlling tty. The runtime keeps
	 * tracking descendants that later start a new Linux session. */
	char *av[] = { "setsid", "/usr/bin/bash", "-c", cmd, NULL };
	lkl_sys_mkdir("/run/user", 0755);
	lkl_sys_mkdir("/run/user/0", 0700);
	int o1 = -1, o2 = -1, devnull = -1;
	if (out_fd < 0)
		out_fd = devnull = (int)lkl_sys_open("/dev/null", LKL_O_RDWR | LKL_O_CLOEXEC, 0);
	o1 = (int)lkl_sys_fcntl(1, 1030 /* F_DUPFD_CLOEXEC */, 10);
	o2 = (int)lkl_sys_fcntl(2, 1030, 10);
	lkl_sys_dup3(out_fd, 1, 0);
	lkl_sys_dup3(out_fd, 2, 0);
	long pid = nx2_spawn_session("/usr/bin/setsid", av, envp);
	if (o1 >= 0) {
		lkl_sys_dup3(o1, 1, 0);
		lkl_sys_close(o1);
	}
	if (o2 >= 0) {
		lkl_sys_dup3(o2, 2, 0);
		lkl_sys_close(o2);
	}
	if (devnull >= 0)
		lkl_sys_close(devnull);
	NX2_LOGI(GFX, 16110, "launch \"%s\" (%s): pid %ld", command, layout + 19, pid);
	return pid;
}

int nx2_gfx_running(long pid, int *status)
{
	int st = 0;
	if (pid <= 0)
		return 0;
	long r = nx2_wait_child(pid, &st, 1 /* WNOHANG */);
	if (r == -LKL_EINTR)
		return 1;
	if (r == pid || r < 0) {
		if (status)
			*status = st;
		NX2_LOGI(GFX, 16111, "program pid %ld ended, status %#x", pid, st);
		return 0;
	}
	return 1;
}

int nx2_gfx_stop(long pid, int wait_ms, int limit_ms)
{
	if (pid <= 0)
		return 0;
	/* Give the session time to exit gracefully, then reap helpers too. */
	NX2_OP(GFX, 16205, "session %ld: TERM", pid);
	nx2_signal_session((int)pid, 15);
	NX2_OP(GFX, 16206, "session %ld: reap", pid);
	int done = 0;
	for (int waited = 0; waited <= limit_ms; waited += 50) {
		nx2_reap_orphans();
		if (!waited)
			NX2_OP(GFX, 16211, "session %ld: join finished threads", pid);
		nx2_reap_threads();
		if (!waited)
			NX2_OP(GFX, 16212, "session %ld: poll leader", pid);
		if (!done)
			done = !nx2_gfx_running(pid, NULL);
		if (!waited)
			NX2_OP(GFX, 16213, "session %ld: wait for descendants, leader_done=%d", pid, done);
		if (waited == wait_ms)
			NX2_OP(GFX, 16207, "session %ld: stop remaining guests", pid);
		int alive = nx2_signal_session((int)pid, waited >= wait_ms && (waited-wait_ms)%200 == 0 ? 9 : 0);
		if (done && !alive && !nx2_session_pending((int)pid))
			return 0;
		nx2h_sleep_ns(50000000);
	}
	NX2_LOGW(GFX, 16112, "graphical session %ld did not stop in time", pid);
	nx2_dump_threads("graphics stop");
	nx2diag_flush(1);
	return -1;
}

void nx2_gfx_close(void)
{
	NX2_OP(GFX, 16208, "release input and framebuffer");
	refresh_stop();
	nx2_input_close();
	if (pixels)
		nx2_shared_put(pixels);
	pixels = NULL;
	if (fb >= 0)
		lkl_sys_close(fb);
	fb = -1;
	NX2_OP(GFX, 16209, "join idle workers");
	nx2_mn_drain_idle();
}
