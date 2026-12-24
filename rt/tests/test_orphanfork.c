/* SPDX-License-Identifier: GPL-2.0-or-later
 * No guest memory may stay behind when the owner of a shared memory ends
 * before its forked children (share.c). On the console a single block left
 * at exit keeps the program from handing over to the homebrew loader. */
#include <stdio.h>
#include <lkl.h>
#include "rt.h"
#include "mm/va.h"
#include "nx2kernel.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static uint64_t data_bytes(void)
{
	struct nx2h_stats st;
	nx2h_stats(&st);
	return st.data_bytes;
}

int main(int argc, char **argv)
{
	CHECK(argc == 2 && !nx2h_init());
	const struct nx2h_info *info = nx2h_info();
	nx2_va_init(info->data_lo, info->data_hi, info->image_lo, info->image_hi);
	CHECK(!nx2k_start(64ULL << 20, NULL));
	FILE *in = fopen(argv[1], "rb");
	CHECK(in);
	int fd = lkl_sys_open("/orphanfork", LKL_O_WRONLY | LKL_O_CREAT, 0755);
	CHECK(fd >= 0);
	char buf[16384];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), in)))
		CHECK(lkl_sys_write(fd, buf, n) == (long)n);
	CHECK(!ferror(in) && !fclose(in) && !lkl_sys_close(fd));
	struct { uint64_t handler, flags, mask; } dfl = {0};
	long sa[6] = { 17, (long)&dfl, 0, 8, 0, 0 };
	CHECK(!lkl_syscall(134, sa));

	static const struct { const char *how; int status; } run[] = {
		{ "plain", 42 << 8 }, { "exit", 42 << 8 }, { "kill", 9 }, { "exec", 42 << 8 }, { "exit", 42 << 8 },
	};
	uint64_t base = 0;
	int bad = 0;
	for (unsigned i = 0; i < sizeof(run) / sizeof(run[0]); i++) {
		char *args[] = { "/orphanfork", (char *)run[i].how, NULL }, *env[] = { NULL };
		int status = 0;
		long pid = nx2_spawn(args[0], args, env);
		CHECK(pid > 0 && nx2_wait_child(pid, &status, 0) == pid);
		CHECK(!nx2_guest_drain(5000));
		uint64_t now = data_bytes();
		if (!i)
			base = now;
		printf("%-5s status=%#x data=%llu KiB (base %llu)\n", run[i].how, status,
		       (unsigned long long)now >> 10, (unsigned long long)base >> 10);
		CHECK(status == run[i].status);
		bad += now != base;
	}
	CHECK(!bad);
	nx2_sigtramp_close();
	nx2_image_cache_clear();
	struct nx2h_stats st;
	nx2h_stats(&st);
	CHECK(!st.image_maps);
	nx2k_stop();
	return 0;
}
