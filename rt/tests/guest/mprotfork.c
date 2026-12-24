/* mprotect parts of one mapping, then fork: the snapshot must only read
 * readable pages (NX2PC 0.5.0 split of data areas) */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
int main(void)
{
	size_t pg = 4096, n = 64;
	char *m = mmap(NULL, n * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) return 1;
	memset(m, 'x', n * pg);
	if (mprotect(m + 8 * pg, 8 * pg, PROT_NONE)) return 2;      /* hole */
	if (mprotect(m + 40 * pg, 4 * pg, PROT_READ)) return 3;     /* read-only part */
	if (mprotect(m + 50 * pg, 2 * pg, PROT_READ | PROT_WRITE)) return 4;  /* already RW */
	m[0] = 'a'; m[63 * pg] = 'z';
	pid_t c = fork();
	if (c == 0) {
		m[1] = 'c';   /* child writes into the parent's memory view */
		_exit(m[0] == 'a' && m[63 * pg] == 'z' && m[40 * pg] == 'x' ? 0 : 5);
	}
	int st = 0;
	waitpid(c, &st, 0);
	printf("mprotect-fork: child %d, parent sees m[1]=%c (expected x), m[40p]=%c\n", WEXITSTATUS(st), m[1], m[40 * pg]);
	return WEXITSTATUS(st) || m[1] != 'x';
}
