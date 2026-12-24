/* SPDX-License-Identifier: GPL-2.0-or-later
 * LD_PRELOAD helper for Python (rt/proc/process.c puts it into its
 * environment, and it takes itself out again for the children).
 *
 * A function of a script that C code can call (ctypes, NumPy, PyGObject) is a
 * few instructions that libffi writes into memory and has run. The console
 * has no memory for both, and without it ctypes does not even load. These
 * instructions are always the same but for two addresses. So here are 4096 of
 * them as ordinary code of a library, with the addresses in a table beside
 * it. Everything else is left to libffi.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SLOTS 4096
#define SELF "/usr/lib/nx2linux/libnx2_ffi.so"
#define EXPORT __attribute__((visibility("default")))
enum { FFI_OK, FFI_BAD_TYPEDEF, FFI_BAD_ABI };

/* what the instructions load: where to go on in libffi, and the closure */
struct slot { void *start, *closure; };
__attribute__((visibility("hidden"), used, aligned(16))) struct slot nx2_ffi_slots[SLOTS];
extern const char nx2_ffi_code[] __attribute__((visibility("hidden")));
__asm__(".text\n"
	".balign 64\n"
	".hidden nx2_ffi_code\n"
	"nx2_ffi_code:\n"
	".set nx2_i, 0\n"
	".rept 4096\n"
	"	adr x17, nx2_ffi_slots + 16 * nx2_i\n"
	"	ldp x16, x17, [x17]\n"
	"	br x16\n"
	"	nop\n"
	".set nx2_i, nx2_i + 1\n"
	".endr\n");
_Static_assert(SLOTS == 4096, "as many as in the table above");

static uint8_t used[SLOTS];
static unsigned next;

struct head { long slot, zero; };   /* before each closure; keeps it aligned to 16 */

/* memory for a closure of libffi, and the address by which it is called */
EXPORT void *ffi_closure_alloc(size_t size, void **code)
{
	struct head *h = malloc(sizeof(*h) + size);
	if (!h || !code)
		goto none;
	unsigned from = __atomic_load_n(&next, __ATOMIC_RELAXED);
	for (unsigned n = 0; n < SLOTS; n++) {
		unsigned i = (from + n) % SLOTS;
		if (__atomic_exchange_n(&used[i], 1, __ATOMIC_ACQUIRE))
			continue;
		__atomic_store_n(&next, i + 1, __ATOMIC_RELAXED);
		*h = (struct head){ .slot = i };
		*code = (void *)(nx2_ffi_code + 16 * i);
		return h + 1;
	}
none:
	free(h);
	return NULL;
}

EXPORT void ffi_closure_free(void *closure)
{
	if (!closure)
		return;
	struct head *h = (struct head *)closure - 1;
	nx2_ffi_slots[h->slot] = (struct slot){ 0 };
	__atomic_store_n(&used[h->slot], 0, __ATOMIC_RELEASE);
	free(h);
}

/* libffi fills in the closure as always, with instructions that nobody runs.
 * They hold the address where it goes on (aarch64/ffi.c):
 *	ldr x16, closure + 16;  adr x17, closure;  br x16 */
EXPORT int ffi_prep_closure_loc(void *closure, void *cif, void (*fn)(void *, void *, void **, void *), void *data, void *code)
{
	static const unsigned char expected[12] = { 0x90, 0, 0, 0x58, 0xf1, 0xff, 0xff, 0x10, 0, 0x02, 0x1f, 0xd6 };
	static int (*libffi)(void *, void *, void (*)(void *, void *, void **, void *), void *, void *);
	int (*f)(void *, void *, void (*)(void *, void *, void **, void *), void *, void *) = __atomic_load_n(&libffi, __ATOMIC_ACQUIRE);
	if (!f) {   /* it came after this library and is not in our scope */
		void *lib = dlopen("libffi.so.8", RTLD_NOW | RTLD_NOLOAD);
		f = lib ? (__typeof__(f))dlsym(lib, "ffi_prep_closure_loc") : NULL;
		if (!f || f == ffi_prep_closure_loc)
			return FFI_BAD_ABI;
		__atomic_store_n(&libffi, f, __ATOMIC_RELEASE);
	}
	int r = f(closure, cif, fn, data, code);
	uintptr_t off = (uintptr_t)code - (uintptr_t)nx2_ffi_code;
	if (r != FFI_OK || off >= 16 * SLOTS)
		return r;
	if (memcmp(closure, expected, sizeof(expected)))
		return FFI_BAD_ABI;   /* another libffi than this was made for: say so, do not jump */
	struct slot *s = &nx2_ffi_slots[off / 16];
	memcpy(&s->start, (char *)closure + 16, sizeof(s->start));
	s->closure = closure;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return FFI_OK;
}

__attribute__((constructor)) static void leave_environment(void)
{
	const char *e = getenv("LD_PRELOAD");
	size_t n = sizeof(SELF) - 1;
	if (!e || strncmp(e, SELF, n) || (e[n] && e[n] != ':'))
		return;
	if (e[n]) {
		char *rest = strdup(e + n + 1);
		if (rest)
			setenv("LD_PRELOAD", rest, 1);
		free(rest);
	} else {
		unsetenv("LD_PRELOAD");
	}
}
