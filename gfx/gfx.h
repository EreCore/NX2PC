/* SPDX-License-Identifier: GPL-2.0-or-later
 * Graphical guest programs: the vfb framebuffer (/dev/fb0, 1280x720 XRGB8888)
 * the host shows, input devices made through uinput, and starting a real
 * program of the Arch system on it (Qt linuxfb, input via libinput/udev).
 */
#ifndef NX2_GFX_GFX_H_
#define NX2_GFX_GFX_H_

#include <stdint.h>

#define NX2_GFX_W 1280
#define NX2_GFX_H 720

/* input (gfx/input.c) */
int nx2_input_open(void);
void nx2_input_close(void);
const char *nx2_input_keyboard_node(void);
const char *nx2_input_pointer_node(void);
int nx2_hid_to_linux(int usage);
void nx2_input_key(int linux_code, int down);
void nx2_input_pointer(int x, int y);
int nx2_input_button(int which, int down);   /* 0 left, 1 right, 2 middle */
void nx2_input_wheel(int steps);

/* display and programs (gfx/display.c); all calls from the host thread
 * that also drives the kernel */
int nx2_gfx_open(void);                       /* fb0 + input + udev records; 0 ok */
/* starts `command` (a shell command line) in its own session under
 * dbus-run-session; xkb layout "de"/"us"; its output goes to out_fd
 * (a kernel fd, -1: /dev/null). Returns the pid or a negative error. */
long nx2_gfx_launch(const char *command, const char *xkb_layout, int out_fd);
/* 1 while the program runs, 0 once it ended (status in *status) */
int nx2_gfx_running(long pid, int *status);
/* SIGTERM to the program's session, SIGKILL after wait_ms, given up after
 * limit_ms. 0 when drained. */
int nx2_gfx_stop(long pid, int wait_ms, int limit_ms);
/* the whole picture as the console shows it into dst (NX2_GFX_W x
 * NX2_GFX_H, pitch dst_px pixels; rgba_out: memory order R,G,B,A as libnx,
 * else XRGB8888): nx2drm's primary plane at its position on black and the
 * cursor plane over it, or /dev/fb0. Returns 1 (KMS), 0 (fb0), -1 (none). */
int nx2_gfx_compose(uint32_t *dst, unsigned dst_px, int rgba_out);
/* Returns 1 if KMS scanout is active (writing its update counter to *seq),
 * 0 if /dev/fb0 is active, or -1 if neither is available. */
int nx2_gfx_scanout_state(unsigned long *seq);
/* 1 once anything was drawn (a KMS buffer is shown, or fb0 is not black) */
int nx2_gfx_has_picture(void);
void nx2_gfx_close(void);

#endif
