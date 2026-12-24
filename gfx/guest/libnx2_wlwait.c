/* SPDX-License-Identifier: GPL-2.0-or-later
 * Tiny LD_PRELOAD helper for parallel KDE Plasma 6 startup on NX2Linux.
 * Allows plasmashell to start loading its ~300 shared libraries in parallel
 * with kwin_wayland instead of waiting ~5 s serially for kwin_wayland to load
 * Mesa/LLVM first. When NX2_WAIT_WAYLAND=1 is set and connect() targets the
 * Wayland socket before kwin_wayland binds it, retry briefly until ready, then
 * strip LD_PRELOAD so child processes never inherit it.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>

typedef int (*connect_fn)(int, const struct sockaddr *, socklen_t);
static connect_fn real_connect_fn;

static connect_fn get_real_connect(void)
{
	connect_fn fn = __atomic_load_n(&real_connect_fn, __ATOMIC_ACQUIRE);
	if (!fn) {
		fn = (connect_fn)dlsym(RTLD_NEXT, "connect");
		__atomic_store_n(&real_connect_fn, fn, __ATOMIC_RELEASE);
	}
	return fn;
}

static int is_wayland_sock(const struct sockaddr *addr, socklen_t addrlen)
{
	if (!addr || addr->sa_family != AF_UNIX || addrlen <= sizeof(sa_family_t))
		return 0;
	const struct sockaddr_un *un = (const struct sockaddr_un *)addr;
	size_t max_len = (size_t)addrlen - sizeof(sa_family_t);
	if (max_len > sizeof(un->sun_path))
		max_len = sizeof(un->sun_path);
	if (max_len == 0 || un->sun_path[0] == '\0')
		return 0;
	size_t n = strnlen(un->sun_path, max_len);
	const char *disp = getenv("WAYLAND_DISPLAY");
	if (!disp || !disp[0])
		disp = "wayland-0";
	size_t dlen = strlen(disp);
	return n > dlen && un->sun_path[n - dlen - 1] == '/' &&
	       memcmp(un->sun_path + n - dlen, disp, dlen) == 0;
}

int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen)
{
	connect_fn real_connect = get_real_connect();
	if (!real_connect) {
		errno = ENOSYS;
		return -1;
	}
	const char *wait = getenv("NX2_WAIT_WAYLAND");
	if (!wait || wait[0] != '1' || !is_wayland_sock(addr, addrlen))
		return real_connect(sockfd, addr, addrlen);

	int r = real_connect(sockfd, addr, addrlen);
	int tries = 0;
	while (r < 0 && (errno == ENOENT || errno == ECONNREFUSED) && tries < 750) {
		struct timespec ts = { 0, 20000000L }; /* 20 ms, max 15 s */
		nanosleep(&ts, NULL);
		tries++;
		r = real_connect(sockfd, addr, addrlen);
	}
	if (r == 0) {
		unsetenv("NX2_WAIT_WAYLAND");
		const char *pl = getenv("LD_PRELOAD");
		if (pl && strstr(pl, "libnx2_wlwait.so"))
			unsetenv("LD_PRELOAD");
	}
	return r;
}
