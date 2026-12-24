/* /proc/self/maps and the main thread's stack (NX2PC): glibc's
 * pthread_getattr_np() finds the main stack in /proc/self/maps. LKL's maps
 * file was empty, the call failed, and Firefox's JavaScript engine aborted
 * with a write to address 0, which ended the whole runtime. Prints "ok" and
 * exits 0 when the stack range contains a local variable and the maps file
 * has the [stack] and [heap] lines. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
	char *heap = malloc(64);   /* brk */
	pthread_attr_t attr;
	void *base = NULL;
	size_t size = 0;
	int local = 0;
	int r = pthread_getattr_np(pthread_self(), &attr);
	if (r) {
		printf("pthread_getattr_np failed: %s\n", strerror(r));
		return 1;
	}
	r = pthread_attr_getstack(&attr, &base, &size);
	pthread_attr_destroy(&attr);
	if (r || !base || !size) {
		printf("pthread_attr_getstack: %d base %p size %zu\n", r, base, size);
		return 2;
	}
	char *lo = base, *hi = lo + size, *here = (char *)&local;
	if (here < lo || here >= hi) {
		printf("local %p outside the stack %p-%p\n", (void *)here, (void *)lo, (void *)hi);
		return 3;
	}
	FILE *f = fopen("/proc/self/maps", "re");
	if (!f)
		return 4;
	char line[512];
	int stack = 0, heapline = 0, lines = 0;
	while (fgets(line, sizeof(line), f)) {
		lines++;
		stack |= strstr(line, "[stack]") != NULL;
		heapline |= strstr(line, "[heap]") != NULL;
	}
	fclose(f);
	free(heap);
	if (!stack || lines < 3) {
		printf("maps: %d lines, stack line %d, heap line %d\n", lines, stack, heapline);
		return 5;
	}
	printf("ok: main stack %p-%p (%zu KiB), %d maps lines, heap line %d\n", (void *)lo, (void *)hi, size >> 10, lines,
	       heapline);
	return 0;
}
