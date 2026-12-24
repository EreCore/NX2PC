/* SPDX-License-Identifier: GPL-2.0-or-later
 * Memory for generated code beside the program, asked for as LuaJIT does it
 * (lj_mcode.c): a wish for an address within 62 MiB of its own code, writable
 * or executable but never both. Same results on Linux. */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define AREA 65536
#define REACH (62L << 20)
static int bad;
#define T(ok, ...) do { int ok_ = !!(ok); bad += !ok_; printf(ok_ ? "ok   " : "FAIL "); printf(__VA_ARGS__); puts(""); } while (0)

static __attribute__((noinline)) int home(int x) { return x + 1; }

/* memory in reach of home(), and how many wishes that took */
static uint32_t *get(unsigned *seed, int *tries)
{
	uintptr_t target = (uintptr_t)home & ~0xffffUL;
	for (*tries = 1; *tries <= 32; ++*tries) {
		uintptr_t hint = target - REACH + (((uintptr_t)rand_r(seed) << 16) % (2 * REACH));
		void *p = mmap((void *)hint, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED)
			return NULL;
		if (labs((long)((uintptr_t)p - target)) < REACH)
			return p;
		munmap(p, AREA);
	}
	return NULL;
}

/* int f(int x) { return home(x) + n; } with a branch straight to home() */
static int put(uint32_t *p, int n)
{
	if (mprotect(p, AREA, PROT_READ | PROT_WRITE))
		return -1;
	long d = (long)((uintptr_t)home - (uintptr_t)(p + 1)) / 4;
	p[0] = 0xa9bf7bfd;                                   /* stp x29, x30, [sp, #-16]! */
	p[1] = 0x94000000 | ((uint32_t)d & 0x3ffffff);       /* bl home */
	p[2] = 0x11000000 | (uint32_t)n << 10;               /* add w0, w0, #n */
	p[3] = 0xa8c17bfd;                                   /* ldp x29, x30, [sp], #16 */
	p[4] = 0xd65f03c0;                                   /* ret */
	p[5] = 0xd41234a1;                                   /* a number that looks like a system call */
	if (mprotect(p, AREA, PROT_READ | PROT_EXEC))
		return -1;
	__builtin___clear_cache((char *)p, (char *)(p + 6));
	return 0;
}

static int run(uint32_t *p, int x) { return ((int (*)(int))(void *)p)(x); }

static void *worker(void *arg)
{
	unsigned seed = (unsigned)(uintptr_t)arg;
	long wrong = 0;
	for (int k = 0; k < 6; k++) {
		int tries;
		uint32_t *p = get(&seed, &tries);
		if (!p)
			return (void *)-1L;
		for (int n = 0; n < 60; n++) {
			if (put(p, n) || run(p, 5) != 6 + n)
				wrong++;
			for (int i = 0; i < 200; i++)
				wrong += run(p, i) != i + 1 + n;
		}
		munmap(p, AREA);
	}
	return (void *)wrong;
}

int main(void)
{
	unsigned seed = 1;
	int most = 0, tries, wrong = 0;
	uint32_t *a[40];
	for (int i = 0; i < 40; i++) {
		a[i] = get(&seed, &tries);
		most = tries > most ? tries : most;
		if (!a[i] || put(a[i], i))
			wrong++;
	}
	T(!wrong, "40 areas in reach of the program (at most %d wishes)", most);
	if (wrong)
		return 1;
	for (int r = 0; r < 5; r++)
		for (int i = 0; i < 40; i++)
			wrong += run(a[i], r) != r + 1 + i;
	T(!wrong, "all of them run");
	for (int i = 0; i < 40; i += 3)
		wrong += put(a[i], i + 100) || run(a[i], 1) != 102 + i || run(a[i + (i < 39)], 1) != 2 + i + (i < 39 ? 1 : 100);
	T(!wrong, "changed, and their neighbours not");
	pid_t c = fork();
	if (!c) {
		int w = 0;
		for (int i = 1; i < 40; i += 3)
			w += run(a[i], 1) != 2 + i;
		uint32_t *own = get(&seed, &tries);
		_exit(w || !own || put(own, 3) || run(own, 1) != 5);
	}
	int st = -1;
	waitpid(c, &st, 0);
	for (int i = 1; i < 40; i += 3)
		wrong += run(a[i], 1) != 2 + i;
	T(!st && !wrong, "after a fork: both have the code, and the child makes more (status %#x)", st);
	for (int i = 0; i < 40; i++)
		munmap(a[i], AREA);
	pthread_t t[4];
	for (long i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, worker, (void *)(i + 10));
	long sum = 0;
	for (int i = 0; i < 4; i++) {
		void *r;
		pthread_join(t[i], &r);
		sum += (long)r;
	}
	T(!sum, "four threads, each with its own (%ld wrong)", sum);
	wrong = 0;
	for (int i = 0; i < 300; i++) {
		uint32_t *p = get(&seed, &tries);
		wrong += !p || put(p, i) || run(p, 0) != 1 + i || munmap(p, AREA);
	}
	T(!wrong, "300 more, one after the other");
	void *big = mmap((void *)((uintptr_t)home & ~0xffffUL), 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (big != MAP_FAILED)
		memset(big, 1, 1 << 20);
	T(big != MAP_FAILED && ((char *)big)[(1 << 20) - 1] == 1, "a large one with such a wish is ordinary memory");
	printf("BESIDECODE-%s %d failures\n", bad ? "ERROR" : "OK", bad);
	return bad != 0;
}
