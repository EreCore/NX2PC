/* SPDX-License-Identifier: GPL-2.0-or-later
 * After a fatal error NX2PC may only go back to the loader when none of
 * its threads can run again (host/horizon/exit_policy.h). Here the kernel,
 * the network and guest programs are running: programs that wait for ever,
 * programs that never stop calling the kernel, and with "spinner" one that
 * computes without any system call, which nobody can send away: then the
 * count must not reach zero and the way to the loader stays closed. */
#include <elf.h>
#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include "rt.h"
#include "mm/va.h"
#include "nx2kernel.h"
#include "../../host/horizon/exit_policy.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

struct object {
	Elf64_Ehdr eh;
	Elf64_Phdr ph[2];
	uint32_t code[4];
};

static struct object object(int flags)
{
	struct object o = {
		.eh = { .e_ident = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT},
			.e_type = ET_DYN, .e_machine = EM_AARCH64, .e_phoff = sizeof(Elf64_Ehdr),
			.e_phentsize = sizeof(Elf64_Phdr), .e_phnum = 1 },
		.ph = {{ .p_type = PT_LOAD, .p_flags = flags, .p_filesz = sizeof(o),
			 .p_memsz = 4096, .p_align = 65536 }},
		.code = {0xd4000001, 0xd503205f, 0xd65f03c0, 0}
	};
	return o;
}

static int write_elf(const char *path, const uint32_t insns[4])
{
	struct object o = object(PF_R | PF_X);
	o.eh.e_entry = __builtin_offsetof(struct object, code);
	memcpy(o.code, insns, sizeof(o.code));
	int fd = (int)lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0755);
	if (fd < 0)
		return -1;
	long w = lkl_sys_write(fd, (char *)&o, sizeof(o));
	lkl_sys_close(fd);
	return w == (long)sizeof(o) ? 0 : -1;
}

int main(int argc, char **argv)
{
	int spinner = argc > 1 && !strcmp(argv[1], "spinner");
	CHECK(!nx2h_init());
	const struct nx2h_info *info = nx2h_info();
	nx2_va_init(info->data_lo, info->data_hi, info->image_lo, info->image_hi);
	CHECK(!nx2k_start(64ULL << 20, NULL));
	CHECK(!nx2k_net_start());
	static const uint32_t wait_for_ever[4] = { 0xd2800928u, 0xd4000001u, 0x17ffffffu, 0 };   /* ppoll(0, 0, 0, 0) */
	static const uint32_t never_rests[4] = { 0xd2801588u, 0xd4000001u, 0x17ffffffu, 0 };     /* getpid() */
	static const uint32_t computes[4] = { 0x14000000u, 0, 0, 0 };                            /* b . */
	CHECK(!write_elf("/wait", wait_for_ever) && !write_elf("/busy", never_rests) && !write_elf("/spin", computes));
	char *envp[] = { NULL }, *aw[] = { "/wait", NULL }, *ab[] = { "/busy", NULL }, *as[] = { "/spin", NULL };
	for (int i = 0; i < 12; i++)
		CHECK(nx2_spawn("/wait", aw, envp) > 0);
	for (int i = 0; i < 3; i++)
		CHECK(nx2_spawn("/busy", ab, envp) > 0);
	if (spinner)
		CHECK(nx2_spawn("/spin", as, envp) > 0);
	nx2h_sleep_ns(400000000);
	int before = nx2h_running_threads();
	CHECK(before > 25);   /* kernel threads, network, timers, programs */
	uint64_t t0 = nx2h_monotonic_ns();
	nx2h_request_fatal_shutdown("test");
	CHECK(nx2h_quiesce_threads(3000) == spinner);
	printf("%d threads, %d left after %llu ms\n", before, nx2h_running_threads(),
	       (unsigned long long)((nx2h_monotonic_ns() - t0) / 1000000));
	CHECK(nx2_emergency_handoff(nx2h_running_threads(), 0, 0, 0, 0) == !spinner);
	fflush(NULL);
	_exit(0);   /* the kernel is gone in the middle of its work */
}
