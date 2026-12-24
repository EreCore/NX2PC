#define _GNU_SOURCE
/* SPDX-License-Identifier: GPL-2.0-or-later
 * wake - guest test: a thread wakes the main thread, which waits in
 * ppoll/poll on an eventfd (as GLib's and Qt's main loops do), then on a
 * pipe. Prints the wake-up time; exit 0 if every wake-up came within 2 s. */
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

static int efd, pfd[2];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void *waker(void *arg)
{
	usleep(500000);
	uint64_t one = 1;
	if ((long)arg == 0)
		write(efd, &one, 8);
	else
		write(pfd[1], "x", 1);
	return NULL;
}
static int run(int kind, int use_ppoll)
{
	pthread_t th;
	struct pollfd p = { kind == 0 ? efd : pfd[0], POLLIN, 0 };
	double t0 = now();
	pthread_create(&th, NULL, waker, (void *)(long)kind);
	int r;
	if (use_ppoll) {
		struct timespec to = { 5, 0 };
		r = ppoll(&p, 1, &to, NULL);
	} else {
		r = poll(&p, 1, 5000);
	}
	double dt = now() - t0;
	pthread_join(th, NULL);
	char b[8];
	read(p.fd, b, kind == 0 ? 8 : 1);
	printf("wake: %s %s: r=%d after %.2f s %s\n", kind == 0 ? "eventfd" : "pipe", use_ppoll ? "ppoll" : "poll", r, dt,
	       r == 1 && dt < 2 ? "OK" : "ERROR");
	return r == 1 && dt < 2 ? 0 : 1;
}
/* two threads blocked in poll at once (GLib: main loop + GDBus worker):
 * B waits in poll on pipe b, C writes b after 0.5 s, B then wakes main */
static int bfd[2];
static void *b_thread(void *arg)
{
	struct pollfd p = { bfd[0], POLLIN, 0 };
	poll(&p, 1, -1);
	uint64_t one = 1;
	write(efd, &one, 8);
	return NULL;
}
static void *c_thread(void *arg)
{
	usleep(500000);
	write(bfd[1], "x", 1);
	return NULL;
}
static int run_two(void)
{
	pthread_t b, c;
	pipe(bfd);
	struct pollfd p = { efd, POLLIN, 0 };
	double t0 = now();
	pthread_create(&b, NULL, b_thread, NULL);
	usleep(100000);   /* B is in poll before main */
	pthread_create(&c, NULL, c_thread, NULL);
	struct timespec to = { 5, 0 };
	int r = ppoll(&p, 1, &to, NULL);
	double dt = now() - t0;
	printf("wake: two waiting threads: r=%d after %.2f s %s\n", r, dt, r == 1 && dt < 2 ? "OK" : "ERROR");
	fflush(stdout);
	return r == 1 && dt < 2 ? 0 : 1;
}

int main(void)
{
	efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	pipe(pfd);
	int bad = run(0, 1) + run(0, 0) + run(1, 1) + run(1, 0);
	uint64_t v;
	read(efd, &v, 8);
	bad += run_two();
	return bad;
}
