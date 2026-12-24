/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2-prof - Ultra-lightweight guest CLI for NX2Linux 0.6.3 Background Profiler.
 *
 * Usage:
 *   nx2-prof [summary]           Print full live profiler report & mirror to /run/nx2linux/profile-live.txt
 *   nx2-prof save [filename]     Save profiler report directly to sdmc:/NX2Diagnostics/NX2PC/
 *   nx2-prof mark <stage> [msg]  Record a boot or app-launch milestone (<0.1 ms overhead)
 *   nx2-prof sample              Force one immediate resource/I/O/FPS/GPU snapshot
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../host/include/nx2hw.h"
#include "../../diag/include/nx2prof.h"

int main(int argc, char **argv)
{
	const char *cmd = (argc >= 2) ? argv[1] : "summary";

	if (!strcmp(cmd, "mark")) {
		if (argc < 3)
			return 2;
		const char *detail = (argc >= 4) ? argv[3] : "";
		return syscall(NX2_SYS_PROF_CTL, (long)NX2_PROF_OP_MARK, argv[2], detail) == 0 ? 0 : 1;
	}
	if (!strcmp(cmd, "sample")) {
		return syscall(NX2_SYS_PROF_CTL, (long)NX2_PROF_OP_SAMPLE, 0L, 0L) == 0 ? 0 : 1;
	}
	if (!strcmp(cmd, "save")) {
		const char *fname = (argc >= 3) ? argv[2] : NULL;
		long n = syscall(NX2_SYS_PROF_CTL, (long)NX2_PROF_OP_SAVE, fname, 0L);
		if (n < 0) {
			fprintf(stderr, "nx2-prof: save failed (%ld)\n", n);
			return 1;
		}
		printf("saved profiler report (%ld bytes) to sdmc:/NX2Diagnostics/NX2PC/%s\n",
		       n, fname ? fname : "profile-<session>.txt");
		return 0;
	}

	size_t cap = 128 * 1024;
	char *buf = malloc(cap);
	if (!buf)
		return 1;
	long n = syscall(NX2_SYS_PROF_CTL, (long)NX2_PROF_OP_SUMMARY, buf, (long)cap);
	if (n < 0) {
		fprintf(stderr, "nx2-prof: summary failed (%ld)\n", n);
		free(buf);
		return 1;
	}
	if (n > 0) {
		fwrite(buf, 1, (size_t)n, stdout);
		mkdir("/run/nx2linux", 0755);
		int fd = open("/run/nx2linux/profile-live.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			(void)write(fd, buf, (size_t)n);
			close(fd);
		}
	}
	free(buf);
	return 0;
}
