/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_TERMINAL_H
#define NX2_TERMINAL_H
#include <stddef.h>
#include <switch.h>

struct nx2_term_host {
	void (*net_on)(char *msg, size_t size);       /* the guest network */
	void (*wifi_select)(char *msg, size_t size);  /* Horizon WLAN applet / status */
	/* menu actions of the Development Bridge (NULL in release builds) */
	void (*bridge_on)(char *msg, size_t size);
	void (*bridge_revoke)(char *msg, size_t size);
	const char *(*bridge_state)(void);
};

/* Runs the terminal until the user closes NX2PC in the menu (returns 0)
 * or the system asks the program to exit (returns 1, *exit_requested set).
 * -1: no framebuffer/terminal; the caller goes on without it. */
int nx2_terminal_run(PadState *pad, const struct nx2_term_host *host, int *exit_requested);
/* After a fatal error, main thread only. _close gives the screen back once
 * no other thread uses the driver. _screen writes the reason and what to do
 * onto the screen as it is (-1: not possible); interrupted: the main thread
 * was torn out of a call, perhaps one that was drawing. */
void nx2_terminal_emergency_close(void);
int nx2_terminal_emergency_screen(const char *reason, int interrupted);
#endif
