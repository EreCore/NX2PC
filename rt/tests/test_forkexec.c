/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <lkl.h>
#include "rt.h"
#include "mm/va.h"
#include "nx2kernel.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, char **argv)
{
	CHECK(argc == 2 && !nx2h_init());
	const struct nx2h_info *info = nx2h_info();
	nx2_va_init(info->data_lo, info->data_hi, info->image_lo, info->image_hi);
	CHECK(!nx2k_start(64ULL << 20, NULL));
	FILE *in = fopen(argv[1], "rb");
	CHECK(in);
	int fd = lkl_sys_open("/forkexec", LKL_O_WRONLY | LKL_O_CREAT, 0755);
	CHECK(fd >= 0);
	char buf[16384];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), in)))
		CHECK(lkl_sys_write(fd, buf, n) == (long)n);
	CHECK(!ferror(in) && !fclose(in) && !lkl_sys_close(fd));

	/* Restore SIGCHLD to SIG_DFL so the host can collect both statuses. */
	struct { uint64_t handler, flags, mask; } dfl = {0};
	long sa[6] = { 17, (long)&dfl, 0, 8, 0, 0 };
	CHECK(!lkl_syscall(134, sa));
	char *args[] = { "/forkexec", NULL, NULL }, *env[] = { NULL };
	for (int i = 0; i < 2; i++) {
		int status = 0;
		long pid = nx2_spawn(args[0], args, env);
		CHECK(pid > 0 && nx2_wait_child(pid, &status, 0) == pid);
		CHECK(status == (42 << 8));
		args[1] = "replaced";   /* a new process after the exec */
	}
	CHECK(!nx2_guest_drain(5000));
	nx2_sigtramp_close();
	nx2_image_cache_clear();
	nx2k_stop();
	return 0;
}
