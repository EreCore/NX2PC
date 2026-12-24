/* SPDX-License-Identifier: GPL-2.0-or-later
 * What cannot be mapped is refused, and not mapped as something else: rings
 * of io_uring (libuv found zeros in them and gave up: CMake, Node.js), other
 * descriptors that are no files, and a file as code that is written to
 * elsewhere (libffi: Python's ctypes ended with it). */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
static int bad;
#define T(ok, ...) do { int o_ = !!(ok); bad += !o_; printf("%s ", o_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); errno = 0; } while (0)
int main(void)
{
	char params[120] = { 0 };
	T(syscall(425, 8, params) == -1 && errno == ENOSYS, "io_uring_setup is not there");
	T(syscall(426, 0, 1, 0, 0, NULL, 0) == -1 && errno == ENOSYS, "nor io_uring_enter");
	T(syscall(427, 0, 0, NULL, 0) == -1 && errno == ENOSYS, "nor io_uring_register");
	int e = eventfd(0, 0);
	T(e >= 0 && mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, e, 0) == MAP_FAILED && errno == ENODEV, "an eventfd is no memory");
	int m = memfd_create("nomap", MFD_CLOEXEC);
	T(m >= 0 && !ftruncate(m, 8192), "a memfd");
	T(mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, m, 0) == MAP_FAILED && errno == EACCES, "not as code, shared");
	char *a = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0), *b = mmap(NULL, 4096, PROT_READ, MAP_SHARED, m, 4096);
	T(a != MAP_FAILED && b != MAP_FAILED, "as memory, twice");
	if (a != MAP_FAILED && b != MAP_FAILED) {
		strcpy(a + 4096, "seen");
		T(!strcmp(b, "seen"), "both show the same");
	}
	printf("%s: %d failures\n", bad ? "NOMAP-ERROR" : "NOMAP-OK", bad);
	return bad ? 1 : 0;
}
