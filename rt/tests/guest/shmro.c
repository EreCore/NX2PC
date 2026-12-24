/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Firefox's SharedStringMap pattern (0.6.4 MOZ_CRASH at libxul+0x6800c7c):
 * a memfd, a second read-only descriptor of it opened through
 * /proc/self/fd with a LOWER number than the writable one, the header
 * written through a shared mapping, the mapping dropped, the writable
 * descriptor closed and the read-only one mapped. The data must be there.
 * Also: a read-only mapping that stays while the writable one goes. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#define MAGIC 0x9e3779b9u

static int round_trip(int keep_ro_mapping, int replace_fd)
{
	int low = open("/dev/null", O_RDONLY);        /* reserve a low number */
	int rw = memfd_create("nx2-shmro", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (low < 0 || rw < 0 || ftruncate(rw, 65536))
		return 10;
	char path[64];
	snprintf(path, sizeof(path), "/proc/self/fd/%d", rw);
	close(low);                                    /* as another thread would */
	int ro = open(path, O_RDONLY | O_CLOEXEC);
	if (ro < 0 || ro > rw)
		return 11;                             /* the test needs ro < rw */
	uint32_t *w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
	if (w == MAP_FAILED)
		return 12;
	uint32_t *keep = NULL;
	if (keep_ro_mapping) {
		keep = mmap(NULL, 65536, PROT_READ, MAP_SHARED, ro, 0);
		if (keep == MAP_FAILED)
			return 13;
	}
	if (replace_fd) {
		struct rlimit lim;
		int high = 512;
		if (!getrlimit(RLIMIT_NOFILE, &lim) && lim.rlim_max >= 1537) {
			if (lim.rlim_cur < 1537) {
				lim.rlim_cur = 1537;
				if (setrlimit(RLIMIT_NOFILE, &lim))
					return 18;
			}
			high = 1536;
		}
		int dupfd = fcntl(rw, F_DUPFD_CLOEXEC, high);
		printf("shmro: writable duplicate fd %d\n", dupfd);
		if (dupfd < 0)
			return 17;
		close(rw);
		rw = dupfd;
	}
	w[0] = MAGIC;
	w[16383] = 0x12345678u;
	munmap(w, 65536);
	fcntl(rw, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE);
	close(rw);
	if (keep)
		munmap(keep, 65536);
	uint32_t buf[1] = { 0 };
	if (pread(ro, buf, 4, 0) != 4 || buf[0] != MAGIC)
		return 14;                             /* the file has the data */
	uint32_t *r = mmap(NULL, 65536, PROT_READ, MAP_SHARED, ro, 0);
	if (r == MAP_FAILED)
		return 15;
	int ok = r[0] == MAGIC && r[16383] == 0x12345678u;
	munmap(r, 65536);
	close(ro);
	return ok ? 0 : 16;
}

int main(void)
{
	int a = round_trip(0, 0), b = round_trip(1, 0), c = round_trip(1, 1);
	printf("shmro: plain %d, with read-only mapping %d, sparse duplicate %d\n", a, b, c);
	if (!a && !b && !c)
		printf("SHMRO-OK\n");
	return a || b || c;
}
