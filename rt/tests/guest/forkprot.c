/* SPDX-License-Identifier: GPL-2.0-or-later
 * What a fork child does to its memory stays its own: the parent's pages
 * keep their contents and their rights. Both run in one memory here, the
 * child on the parent's pages (rt/proc/share.c).
 *   forkprot [case]   one case, or all of them; on a PC a fault is caught,
 * in NX2PC it ends the program, and the last line is missing */
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096ul
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
enum { NONE, READ, FIXED_NONE, FIXED_RW, FIXED_READ, UNMAP, RO_TO_RW, NONE_TO_RW, RO_FIXED, KINDS };
static const char *const kind_name[] = { "mprotect none", "mprotect read", "fixed none", "fixed rw", "fixed read",
					 "munmap", "read-only made rw", "none made rw", "fixed over read-only" };
/* the child ends at once, starts another program, or waits first: the parent goes on meanwhile */
enum { END, EXEC, BLOCK, ENDS };
static const char *const end_name[] = { "ends", "starts a program", "waits" };

static sigjmp_buf back;
static void fault(int s) { siglongjmp(back, s); }
static void *idle(void *a) { pause(); return a; }

static int check(volatile char *m, int kind)
{
	int s = sigsetjmp(back, 1);
	if (s)
		return s == SIGSEGV ? 2 : 3;
	for (unsigned long i = 0; i < 16 * PG; i += 512)
		if (kind != NONE_TO_RW && m[i] != 'p')
			return 1;   /* the parent's contents are lost */
	if (kind != RO_TO_RW && kind != RO_FIXED && kind != NONE_TO_RW)
		for (unsigned long i = 0; i < 16 * PG; i += 512)
			m[i] = 'q';
	return 0;
}

static int one(int kind, int end)
{
	char *m = mmap(NULL, 16 * PG, PROT_READ | PROT_WRITE, ANON, -1, 0);
	if (m == MAP_FAILED)
		return 9;
	memset(m, 'p', 16 * PG);
	char *c = m + 4 * PG;
	unsigned long n = 4 * PG;
	if ((kind == RO_TO_RW || kind == RO_FIXED) && mprotect(m, 16 * PG, PROT_READ))
		return 9;
	if (kind == NONE_TO_RW && mprotect(m, 16 * PG, PROT_NONE))
		return 9;
	int go[2], ready[2];
	if (pipe(go) || pipe(ready))
		return 9;
	pid_t pid = fork();
	if (pid < 0)
		return 9;
	if (!pid) {
		int bad = 0;
		switch (kind) {
		case NONE: bad = mprotect(c, n, PROT_NONE); break;
		case READ: bad = mprotect(c, n, PROT_READ); break;
		case FIXED_NONE: bad = mmap(c, n, PROT_NONE, ANON | MAP_FIXED, -1, 0) != c; break;
		case FIXED_RW: bad = mmap(c, n, PROT_READ | PROT_WRITE, ANON | MAP_FIXED, -1, 0) != c || c[0]; break;
		case FIXED_READ: bad = mmap(c, n, PROT_READ, ANON | MAP_FIXED, -1, 0) != c || c[0]; break;
		case UNMAP: bad = munmap(c, n); break;
		case RO_TO_RW: bad = mprotect(c, n, PROT_READ | PROT_WRITE) || c[0] != 'p'; break;
		case NONE_TO_RW: bad = mprotect(c, n, PROT_READ | PROT_WRITE) || c[0] != 'p'; break;
		case RO_FIXED: bad = mmap(c, n, PROT_READ | PROT_WRITE, ANON | MAP_FIXED, -1, 0) != c || c[0]; break;
		}
		if (!bad && (kind == FIXED_RW || kind >= RO_TO_RW))
			memset(c, 'c', n);
		char b = (char)bad;
		if (write(ready[1], &b, 1) != 1)
			bad = 1;
		if (end == BLOCK) {
			if (read(go[0], &b, 1) != 1)   /* the parent runs until it writes */
				bad = 1;
			if (!bad && (kind == FIXED_RW || kind >= RO_TO_RW))
				for (unsigned long i = 0; i < n; i += 512)
					if (c[i] != 'c')
						bad = 2;   /* the child's own view is lost */
		}
		if (end == EXEC && !bad)
			execl("/usr/bin/true", "true", NULL);
		_exit(bad);
	}
	char b;
	int r = 0;
	if (read(ready[0], &b, 1) != 1 || b)
		r = 4;
	if (end == BLOCK) {
		if (!r)
			r = check(m, kind);
		if (write(go[1], "g", 1) != 1)
			r = 9;
	}
	int st = 0;
	waitpid(pid, &st, 0);
	if (!r && (!WIFEXITED(st) || WEXITSTATUS(st)))
		r = WIFEXITED(st) ? 4 + WEXITSTATUS(st) : 7;
	if (!r && end != BLOCK)
		r = check(m, kind);
	if (!r && kind == NONE_TO_RW) {
		if (mprotect(m, 16 * PG, PROT_READ))
			r = 9;
		else
			for (unsigned long i = 0; i < 16 * PG; i += 512)
				if (m[i] != 'p')
					r = 1;
	}
	close(go[0]); close(go[1]); close(ready[0]); close(ready[1]);
	return r;
}

int main(int argc, char **argv)
{
	static const char *const what[] = { "", "the parent's contents are lost", "the parent faults (SIGSEGV)", "the parent faults",
					    "the child's call failed", "the child failed", "the child's contents are lost",
					    "the child was killed", "?", "setup failed" };
	struct sigaction sa = { .sa_handler = fault };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	int only = argc > 1 ? atoi(argv[1]) : -1, failed = 0, n = 0;
	for (int threads = 0; threads < 2; threads++) {
		pthread_t t;
		if (threads && pthread_create(&t, NULL, idle, NULL))
			return 1;
		for (int k = 0; k < KINDS; k++)
			for (int e = 0; e < ENDS; e++) {
				if (only >= 0 && only != n++)
					continue;
				n += only < 0;
				int r = one(k, e);
				if (r) {
					failed++;
					printf("forkprot: %s, child %s, %s: %s\n", kind_name[k], end_name[e],
					       threads ? "2 threads" : "1 thread", what[r]);
					fflush(stdout);
				}
			}
	}
	if (failed)
		printf("FORKPROT-LOST %d of %d\n", failed, only < 0 ? n : 1);
	else
		printf("FORKPROT-OK %d\n", only < 0 ? n : 1);
	return failed != 0;
}
