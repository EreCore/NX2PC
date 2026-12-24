/* SPDX-License-Identifier: GPL-2.0-or-later
 * LD_PRELOAD helper for GTK 3 programs on a Wayland session (Firefox).
 *
 * GTK 3 has no Wayland protocol for window icons - the compositor takes the
 * icon from the program's .desktop file (app_id) - yet gtk_window_set_icon_name
 * still makes it decode the named icon in every size of the theme when the
 * window is realized. Firefox names its icon ("firefox": 10 PNGs from 16 to
 * 256 pixels), and gdk-pixbuf 2.44 decodes through glycin: per format a
 * loader process (a fork of all of Firefox on NX2Linux) plus about ten
 * threads in Firefox itself - a tenth of the console's 128 threads for an
 * icon nobody sees. On Wayland the two calls below therefore do nothing;
 * on X11 (GDK_BACKEND=x11, MOZ_ENABLE_WAYLAND=0, no WAYLAND_DISPLAY) they
 * are passed on unchanged.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

static int on_wayland(void)
{
	static int answer = -1;
	int a = __atomic_load_n(&answer, __ATOMIC_RELAXED);
	if (a < 0) {
		const char *backend = getenv("GDK_BACKEND");
		const char *moz = getenv("MOZ_ENABLE_WAYLAND");
		const char *display = getenv("WAYLAND_DISPLAY");
		a = display && *display && !(moz && !strcmp(moz, "0")) &&
		    !(backend && strstr(backend, "x11") && !strstr(backend, "wayland"));
		__atomic_store_n(&answer, a, __ATOMIC_RELAXED);
	}
	return a;
}

void gtk_window_set_icon_name(void *window, const char *name)
{
	if (on_wayland())
		return;
	void (*real)(void *, const char *) = (void (*)(void *, const char *))dlsym(RTLD_NEXT, "gtk_window_set_icon_name");
	if (real)
		real(window, name);
}

void gtk_window_set_default_icon_name(const char *name)
{
	if (on_wayland())
		return;
	void (*real)(const char *) = (void (*)(const char *))dlsym(RTLD_NEXT, "gtk_window_set_default_icon_name");
	if (real)
		real(name);
}
