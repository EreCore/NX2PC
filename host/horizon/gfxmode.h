/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_GFXMODE_H
#define NX2_GFXMODE_H
#include <switch.h>

/* Runs `command` (a real graphical program of the guest, Qt linuxfb) on the
 * screen through fb until the user ends it in the menu or it exits
 * (returns 0) or the system asks the program to exit (returns 1,
 * *exit_requested set). -1: no display/input devices in the guest. */
int nx2_gfxmode_run(PadState *pad, Framebuffer *fb, const char *title, const char *command, int kb_layout,
		    int *exit_requested);
/* Called by the terminal loop. On final shutdown all guests have already
 * been joined, so no session polls or signals are needed. */
int nx2_gfxmode_pending(int drained);
#endif
