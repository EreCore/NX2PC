/* SPDX-License-Identifier: GPL-2.0-or-later
 * elfscan: classifies the executable segments of aarch64 ELF files as the
 * loader will (rt/elf/rewrite.c) and prints per-file and total site counts.
 * Usage: elfscan [-q] file...   (non-ELF files are skipped) */
#include "../elf/rewrite.h"
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int quiet = argc > 1 && !strcmp(argv[1], "-q");
	struct nx2_rewrite_stats tot = {0};
	unsigned long nosect = 0, files = 0, text_bytes = 0, span_bytes = 0, max_span = 0;
	const char *max_name = "";
	for (int i = 1 + quiet; i < argc; i++) {
		int fd = open(argv[i], O_RDONLY);
		if (fd < 0)
			continue;
		struct stat sb;
		if (fstat(fd, &sb) || !S_ISREG(sb.st_mode) || sb.st_size < (off_t)sizeof(Elf64_Ehdr)) {
			close(fd);
			continue;
		}
		uint8_t *m = mmap(NULL, sb.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		close(fd);
		if (m == MAP_FAILED)
			continue;
		Elf64_Ehdr *eh = (Elf64_Ehdr *)m;
		if (memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_machine != EM_AARCH64 ||
		    eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > (uint64_t)sb.st_size) {
			munmap(m, sb.st_size);
			continue;
		}
		Elf64_Phdr *ph = (Elf64_Phdr *)(m + eh->e_phoff);
		struct nx2_rewrite_stats st = {0};
		uint64_t lo = ~0ULL, hi = 0;
		for (int k = 0; k < eh->e_phnum; k++) {
			if (ph[k].p_type != PT_LOAD)
				continue;
			if (ph[k].p_vaddr < lo) lo = ph[k].p_vaddr;
			if (ph[k].p_vaddr + ph[k].p_memsz > hi) hi = ph[k].p_vaddr + ph[k].p_memsz;
		}
		/* Code only: sections with SHF_EXECINSTR (the loader does the same;
		 * executable segments also hold .rodata and .eh_frame). */
		int used_sections = 0;
		if (eh->e_shoff && eh->e_shentsize == sizeof(Elf64_Shdr) &&
		    eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) <= (uint64_t)sb.st_size) {
			Elf64_Shdr *sh = (Elf64_Shdr *)(m + eh->e_shoff);
			for (int k = 0; k < eh->e_shnum; k++) {
				if (sh[k].sh_type != SHT_PROGBITS || !(sh[k].sh_flags & SHF_EXECINSTR) ||
				    sh[k].sh_offset + sh[k].sh_size > (uint64_t)sb.st_size)
					continue;
				nx2_scan(m + sh[k].sh_offset, sh[k].sh_size & ~3ULL, sh[k].sh_addr, NULL, NULL, &st);
				text_bytes += sh[k].sh_size;
				used_sections = 1;
			}
		}
		if (!used_sections) {
			nosect++;
			for (int k = 0; k < eh->e_phnum; k++) {
				if (ph[k].p_type != PT_LOAD || !(ph[k].p_flags & PF_X) ||
				    ph[k].p_offset + ph[k].p_filesz > (uint64_t)sb.st_size)
					continue;
				nx2_scan(m + ph[k].p_offset, ph[k].p_filesz & ~3ULL, ph[k].p_vaddr, NULL, NULL, &st);
				text_bytes += ph[k].p_filesz;
			}
		}
		files++;
		uint64_t span = hi > lo ? hi - lo : 0;
		span_bytes += span;
		if (span > max_span) { max_span = span; max_name = argv[i]; }
		if (!quiet && (st.brk || st.hvc_smc || st.mrs_emu || st.msr_trap || st.sysreg_unknown || st.svc > 200))
			printf("%-60s svc=%u brk=%u hvc/smc=%u mrs_emu=%u msr_trap=%u sysreg?=%u inplace=%u span=%luK\n",
			       argv[i], st.svc, st.brk, st.hvc_smc, st.mrs_emu, st.msr_trap, st.sysreg_unknown,
			       st.inplace, (unsigned long)(span >> 10));
		tot.svc += st.svc; tot.brk += st.brk; tot.hvc_smc += st.hvc_smc; tot.mrs_emu += st.mrs_emu;
		tot.msr_trap += st.msr_trap; tot.sysreg_unknown += st.sysreg_unknown; tot.inplace += st.inplace;
		munmap(m, sb.st_size);
	}
	printf("SUMME dateien=%lu text=%luMiB span=%luMiB svc=%u brk=%u hvc/smc=%u mrs_emu=%u msr_trap=%u "
	       "sysreg?=%u inplace=%u groesstes=%s (%luMiB) ohne_sektionen=%lu\n", files, text_bytes >> 20, span_bytes >> 20,
	       tot.svc, tot.brk, tot.hvc_smc, tot.mrs_emu, tot.msr_trap, tot.sysreg_unknown, tot.inplace,
	       max_name, max_span >> 20, nosect);
	return 0;
}
