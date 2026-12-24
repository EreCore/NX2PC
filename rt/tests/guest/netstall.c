/* SPDX-License-Identifier: GPL-2.0-or-later
 * netstall <port> <seconds> - does the system go on while a download runs?
 * Five connections to 10.0.2.2 bring data (checked), another thread asks the
 * kernel for something trivial every millisecond and notes how long that
 * took. tools/test-nat-stall.sh has the other end. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define N 5
static double *waits;
static int n;
static volatile int run = 1;

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void *ask(void *arg)
{
	(void)arg;
	while (run && n < 200000) {
		double t = now();
		syscall(SYS_getppid);
		waits[n++] = now() - t;
		usleep(1000);
	}
	return NULL;
}

static int up(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
	static unsigned char b[1 << 18];
	struct pollfd p[N];
	uint64_t pos[N] = { 0 }, sum = 0;
	if (argc < 3 || !(waits = calloc(200000, sizeof(double))))
		return 2;
	double connect_ms = 0;
	for (int i = 0; i < N; i++) {
		struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(argv[1])) };
		inet_aton("10.0.2.2", &sa.sin_addr);
		p[i] = (struct pollfd){ socket(AF_INET, SOCK_STREAM, 0), POLLIN, 0 };
		double t = now();
		if (p[i].fd < 0 || connect(p[i].fd, (struct sockaddr *)&sa, sizeof(sa))) {
			perror("connect");
			return 1;
		}
		connect_ms += (now() - t) / N;
	}
	pthread_t t;
	pthread_create(&t, NULL, ask, NULL);
	double t0 = now(), end = t0 + atof(argv[2]) * 1000;
	int wrong = 0;
	while (now() < end && !wrong) {
		if (poll(p, N, 1000) <= 0)
			continue;
		for (int i = 0; i < N; i++) {
			if (!p[i].revents)
				continue;
			ssize_t r = recv(p[i].fd, b, sizeof(b), 0);
			if (r <= 0) {
				wrong = 1;
				break;
			}
			for (ssize_t k = 0; k < r; k += 509)   /* the server sends 0, 1 ... 250, 0 ... */
				wrong += b[k] != (pos[i] + (uint64_t)k) % 251;
			pos[i] += (uint64_t)r;
			sum += (uint64_t)r;
		}
	}
	double s = (now() - t0) / 1000;
	run = 0;
	pthread_join(t, NULL);
	qsort(waits, (size_t)n, sizeof(double), up);
	double lost = 0;
	int over = 0;
	for (int i = 0; i < n; i++)
		if (waits[i] > 8) {
			lost += waits[i];
			over++;
		}
	printf("NETSTALL %.1f MB/s, connected in %.1f ms; a system call took %.2f ms (median), %.1f (99 of 100), %.1f (longest); "
	       "%d of %d over 8 ms, %.0f %% of the time%s\n", (double)sum / 1e6 / s, connect_ms, waits[n / 2], waits[n * 99 / 100],
	       waits[n - 1], over, n, lost / 10 / s, wrong ? "; WRONG DATA" : "");
	return wrong || !sum;
}
