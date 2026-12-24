/* SPDX-License-Identifier: GPL-2.0-or-later
 * One file, mapped as a whole and in two overlapping parts, as PipeWire does
 * with its buffers. Each munmap takes the one it means, whatever the order,
 * and at the end nothing is left. Same results on Linux. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int bad;
#define T(ok, ...) do { int ok_ = !!(ok); bad += !ok_; printf(ok_ ? "ok   " : "FAIL "); printf(__VA_ARGS__); puts(""); fflush(stdout); } while (0)
enum { WHOLE = 0x11000, PART = 0x9000, SECOND = 0x8000 };
static const int order[6][3] = { {0,1,2}, {0,2,1}, {1,0,2}, {1,2,0}, {2,0,1}, {2,1,0} };

/* shared mappings of this process: it has no others */
static int left(void)
{
	char line[512], mode[8];
	int n = 0;
	FILE *f = fopen("/proc/self/maps", "r");
	while (f && fgets(line, sizeof(line), f))
		n += sscanf(line, "%*s %7s", mode) == 1 && mode[3] == 's';
	if (f)
		fclose(f);
	return n;
}

int main(void)
{
	static const size_t len[3] = { WHOLE, PART, PART }, off[3] = { 0, 0, SECOND };
	for (int k = 0; k < 6; k++) {
		int wrong = 0;
		for (int round = 0; round < 50; round++) {
			int fd = memfd_create("shmparts-file", MFD_CLOEXEC);
			char *m[3];
			if (fd < 0 || ftruncate(fd, WHOLE))
				return 1;
			for (int i = 0; i < 3; i++)
				m[i] = mmap(NULL, len[i], PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off[i]);
			close(fd);
			for (int i = 0; i < WHOLE; i += 256)
				m[0][i] = (char)(i / 256 + round);
			for (int n = 0; n < 3; n++) {
				/* those still there have the whole contents, also what lay under the others */
				munmap(m[order[k][n]], len[order[k][n]]);
				for (int q = n + 1; q < 3; q++) {
					int i = order[k][q];
					for (size_t at = 0; at < len[i]; at += 256)
						wrong += m[i][at] != (char)((at + off[i]) / 256 + (size_t)round);
				}
			}
		}
		int rest = left();
		T(!wrong && !rest, "order %d%d%d: %d wrong bytes, %d mappings left", order[k][0], order[k][1], order[k][2], wrong, rest);
	}
	printf("SHMPARTS-%s %d failures\n", bad ? "ERROR" : "OK", bad);
	return bad != 0;
}
