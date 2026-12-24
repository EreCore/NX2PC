/* SPDX-License-Identifier: GPL-2.0-or-later
 * What servers do, alone and with threads: wait with room for one event per
 * descriptor they may have (Valkey: 10128), take a connection at 127.0.0.1,
 * also without a network, and read the kernel's settings into a large buffer.
 * Linux refuses only the last one. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

static int bad;
#define T(ok, ...) do { int ok_ = !!(ok); bad += !ok_; printf(ok_ ? "ok   " : "FAIL "); printf(__VA_ARGS__); puts(""); fflush(stdout); } while (0)
static volatile int stop;
static void *other(void *arg) { while (!stop) usleep(1000); return arg; }

static void look(const char *who)
{
	enum { N = 10128, P = 9000 };
	struct epoll_event *ev = calloc(N, sizeof(*ev)), e = { .events = EPOLLIN };
	struct pollfd *p = calloc(P, sizeof(*p));
	int ep = epoll_create1(0), fd[3], hits = 0;
	for (int i = 0; i < 3; i++) {
		fd[i] = eventfd(i != 1, 0);
		e.data.u64 = 1000 + (unsigned)i;
		epoll_ctl(ep, EPOLL_CTL_ADD, fd[i], &e);
	}
	int n = epoll_wait(ep, ev, N, 50);
	for (int i = 0; i < n; i++)
		hits += (int)ev[i].data.u64;
	T(n == 2 && hits == 2002, "%s: room for %d events, %d came (error %d)", who, N, n, n < 0 ? errno : 0);
	T(epoll_wait(ep, ev, 1, 50) == 1, "%s: room for one", who);
	T(epoll_wait(ep, ev, 0, 0) == -1 && errno == EINVAL, "%s: room for none is an error", who);
	for (int i = 0; i < P; i++)
		p[i] = (struct pollfd){ fd[i % 3], POLLIN, 0 };
	n = poll(p, P, 50);
	T(n == P / 3 * 2 && p[P - 1].revents == POLLIN && !p[P - 2].revents, "%s: %d descriptors, %d ready (error %d)", who, P, n, n < 0 ? errno : 0);
	for (int i = 0; i < 3; i++)
		close(fd[i]);
	close(ep);

	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t len = sizeof(sa);
	int l = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), s = -1;
	char got[8] = "";
	n = bind(l, (struct sockaddr *)&sa, len) || listen(l, 5) || getsockname(l, (struct sockaddr *)&sa, &len) ? -1 : 0;
	if (!n && (!connect(c, (struct sockaddr *)&sa, len) || errno == EINPROGRESS)) {
		struct pollfd w = { l, POLLIN, 0 };
		if (poll(&w, 1, 2000) == 1 && (s = accept(l, NULL, NULL)) >= 0 && write(s, "hello", 6) == 6) {
			w.fd = c;
			n = poll(&w, 1, 2000) == 1 ? (int)read(c, got, sizeof(got)) : -2;
		}
	}
	T(n == 6 && got[0] == 'h', "%s: a connection at 127.0.0.1 (%d, error %d)", who, n, n < 0 || s < 0 ? errno : 0);
	close(l), close(c), close(s);

	size_t big = 4 << 20;
	char *b = malloc(big);
	int f = open("/proc/sys/kernel/ostype", O_RDONLY);
	n = (int)read(f, b, big);
	T(n == 6 && b[0] == 'L', "%s: a setting of the kernel into 4 MiB (%d, error %d)", who, n, n < 0 ? errno : 0);
	T(read(f, b, big) == 0, "%s: and its end", who);
	close(f);
	free(b);
	free(ev);
	free(p);
}

int main(void)
{
	struct rlimit r = { 10032, 10032 };
	if (setrlimit(RLIMIT_NOFILE, &r)) {   /* not root: as many as allowed */
		getrlimit(RLIMIT_NOFILE, &r);
		r.rlim_cur = r.rlim_max;
		setrlimit(RLIMIT_NOFILE, &r);
	}
	look("alone");
	pthread_t t;
	pthread_create(&t, NULL, other, NULL);
	look("with a thread");
	stop = 1;
	pthread_join(t, NULL);
	printf("SERVER-%s %d failures\n", bad ? "ERROR" : "OK", bad);
	return bad != 0;
}
