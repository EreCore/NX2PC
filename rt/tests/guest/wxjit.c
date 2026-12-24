/* SPDX-License-Identifier: GPL-2.0-or-later
 * wxjit - verifies W^X JIT slabs (mprotect RW -> RX via ldr:ro / sim)
 * and strict enforcement (RWX refused, raw SVC in JIT code refused).
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	uint32_t *code = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (code == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	/* aarch64: add w0, w0, w1 ; ret */
	code[0] = 0x0b010000u; /* add w0, w0, w1 */
	code[1] = 0xd65f03c0u; /* ret */

	/* 1. RWX must be refused */
	if (mprotect(code, pg, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
		fprintf(stderr, "wxjit: FAIL RWX was permitted\n");
		return 2;
	}
	/* 2. Strict W^X (R|X) must succeed */
	if (mprotect(code, pg, PROT_READ | PROT_EXEC) != 0) {
		perror("wxjit: FAIL mprotect RX");
		return 3;
	}
	int (*add_fn)(int, int) = (int (*)(int, int))(void *)code;
	int r = add_fn(19, 23);
	if (r != 42) {
		fprintf(stderr, "wxjit: FAIL expected 42 got %d\n", r);
		return 4;
	}
	/* 3. Clean unmap */
	if (munmap(code, pg) != 0) {
		perror("wxjit: FAIL munmap");
		return 5;
	}
	/* 4. JIT code containing raw SVC #0 must be refused */
	uint32_t *bad = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (bad == MAP_FAILED)
		return 6;
	bad[0] = 0xd4000001u; /* svc #0 */
	bad[1] = 0xd65f03c0u; /* ret */
	if (mprotect(bad, pg, PROT_READ | PROT_EXEC) == 0) {
		fprintf(stderr, "wxjit: FAIL raw SVC in JIT page was permitted\n");
		return 7;
	}
	munmap(bad, pg);
	printf("wxjit: OK (add=42, RWX refused, SVC refused, clean unmap)\n");
	return 0;
}
