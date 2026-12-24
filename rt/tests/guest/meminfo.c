/* SPDX-License-Identifier: GPL-2.0-or-later
 * /proc/meminfo tells of the memory programs can get: it goes down with what
 * they take and up again when they give it back. LibreWolf decides with it
 * when to unload tabs. Same results on Linux. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static int bad;
#define T(ok, ...) do { int o_ = !!(ok); bad += !o_; printf("%s ", o_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); } while (0)
struct mi { long total, free, avail, cached; int lines; };
static struct mi look(void)
{
	struct mi m = { -1, -1, -1, -1, 0 };
	char l[200];
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(l, sizeof(l), f)) {
		m.lines++;
		sscanf(l, "MemTotal: %ld kB", &m.total);
		sscanf(l, "MemFree: %ld kB", &m.free);
		sscanf(l, "MemAvailable: %ld kB", &m.avail);
		sscanf(l, "Cached: %ld kB", &m.cached);
	}
	if (f)
		fclose(f);
	return m;
}
int main(void)
{
	enum { MB = 1024, SIZE = 300 * MB };   /* kB */
	struct mi a = look();
	T(a.total > 1024 * MB, "total %s", a.total > 1024 * MB ? "above 1 GiB" : "too small");
	T(a.free > 0 && a.free <= a.total && a.avail > 0 && a.avail <= a.total, "free and available within it");
	T(a.lines > 20 && a.cached >= 0, "the other lines are there");
	char *p = mmap(NULL, (size_t)SIZE * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	T(p != MAP_FAILED, "300 MiB taken");
	if (p != MAP_FAILED)
		memset(p, 1, (size_t)SIZE * 1024);
	usleep(150000);
	struct mi b = look();
	T(a.avail - b.avail > SIZE * 3 / 4 && a.avail - b.avail < SIZE * 5 / 4, "available went down by as much");
	T(labs(a.total - b.total) < a.total / 50, "total stayed");
	if (p != MAP_FAILED)
		munmap(p, (size_t)SIZE * 1024);
	usleep(150000);
	struct mi c = look();
	T(c.avail - b.avail > SIZE * 3 / 4, "and up again");
	int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
	char x[9] = "";
	T(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) && read(fd, x, 8) == 8 && !strcmp(x, "MemTotal"), "open and read");
	T(lseek(fd, 0, SEEK_SET) == 0 && read(fd, x, 8) == 8 && !strcmp(x, "MemTotal"), "and from the start again");
	printf("%s: %d failures\n", bad ? "MEMINFO-ERROR" : "MEMINFO-OK", bad);
	return bad ? 1 : 0;
}
