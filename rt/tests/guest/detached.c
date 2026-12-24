/* SPDX-License-Identifier: GPL-2.0-or-later
 * Threads that end: their stacks of 8 MiB come back, also if nobody waits for
 * them, also in a service that left its parent with a fork (gpg-agent starts
 * two such threads every minute). glibc keeps up to 40 MiB of them for the
 * next threads. Same results on Linux. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad, ran;
#define T(ok, ...) do { int ok_ = !!(ok); bad += !ok_; printf(ok_ ? "ok   " : "FAIL "); printf(__VA_ARGS__); puts(""); } while (0)

static long available(void)
{
	char l[128];
	long kb = -1;
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(l, sizeof(l), f))
		if (sscanf(l, "MemAvailable: %ld", &kb) == 1)
			break;
	if (f)
		fclose(f);
	return kb >> 10;
}

static void *work(void *arg)
{
	char b[200000];
	memset(b, 1, sizeof(b));
	__asm__ volatile("" : : "r"(b) : "memory");
	if (arg)
		usleep(3000);
	__atomic_fetch_add(&ran, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static void rounds(int n, int at_once, int detached, const char *what)
{
	int from = ran, failed = 0;
	long before = available();
	for (int i = 0; i < n; i++) {
		pthread_t t[8];
		for (int k = 0; k < at_once; k++) {
			pthread_attr_t a;
			pthread_attr_init(&a);
			if (detached)
				pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
			failed += pthread_create(&t[k], &a, work, (void *)(long)(i & 1)) != 0;
			pthread_attr_destroy(&a);
		}
		for (int k = 0; k < at_once && !detached; k++)
			pthread_join(t[k], NULL);
		while (__atomic_load_n(&ran, __ATOMIC_SEQ_CST) < from + (i + 1) * at_once - failed)
			usleep(500);
		usleep(2000);
	}
	usleep(100000);
	long lost = before - available();
	T(!failed && lost < 60, "%s: %d threads, %ld MiB less than before", what, n * at_once, lost);
}

int main(void)
{
	rounds(4, 2, 0, "warm up");
	rounds(40, 2, 0, "two at a time, joined");
	rounds(40, 2, 1, "two at a time, nobody waits for them");
	rounds(12, 8, 1, "eight at a time, nobody waits for them");
	/* a service: its parent ends and it goes on without another program */
	int end[2];
	char r = 1;
	fflush(stdout);
	if (pipe(end))
		return 1;
	pid_t c = fork();
	if (!c) {
		if (fork())
			_exit(0);
		setsid();
		alarm(20);   /* if it waits for ever */
		usleep(200000);
		bad = 0;
		rounds(10, 2, 0, "a service, joined");
		rounds(4, 2, 1, "a service warms up");
		rounds(40, 2, 1, "a service, two at a time");
		fflush(stdout);
		r = (char)bad;
		_exit(write(end[1], &r, 1) != 1);
	}
	close(end[1]);
	waitpid(c, NULL, 0);
	T(read(end[0], &r, 1) == 1 && !r, "the service lost nothing");
	printf("DETACHED-%s %d failures\n", bad ? "ERROR" : "OK", bad);
	return bad != 0;
}
