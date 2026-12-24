/* SPDX-License-Identifier: GPL-2.0-or-later
 * Runs one shell command inside the guest and returns its output: used by
 * the terminal integration tests. The output goes through a file under /run, so the
 * caller's own descriptors are never touched. One command at a time. */
#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include "../rt.h"
#include "../sync/sync.h"
#include "nx2diag.h"

static struct nx2_mutex lock;
static int lock_ready;
static volatile long exec_pid;   /* the bash of the command running now, 0: none */

int nx2_guest_exec(const char *cmd, char *out, size_t size)
{
	if (!lock_ready) {
		nx2_mutex_init(&lock, 0);
		lock_ready = 1;
	}
	nx2_mutex_lock(&lock);
	static char script[16384];
	snprintf(script, sizeof(script), "( %s ) >/run/nx2-test-output.out 2>&1 </dev/null", cmd);
	char *argv[] = { "bash", "-c", script, NULL };
	char *envp[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "TERM=dumb", "LANG=C.UTF-8", NULL };
	long pid = nx2_spawn("/usr/bin/bash", argv, envp);
	int status = -1;
	out[0] = 0;
	if (pid > 0) {
		int wst = 0;
		__atomic_store_n(&exec_pid, pid, __ATOMIC_RELEASE);
		nx2_wait_child(pid, &wst, 0);
		__atomic_store_n(&exec_pid, 0, __ATOMIC_RELEASE);
		status = (wst & 0x7f) ? 128 + (wst & 0x7f) : (wst >> 8) & 0xff;
		nx2_reap_threads();
		int fd = (int)lkl_sys_open("/run/nx2-test-output.out", LKL_O_RDONLY, 0);
		if (fd >= 0) {
			long n = lkl_sys_read(fd, out, size - 1);
			out[n > 0 ? n : 0] = 0;
			lkl_sys_close(fd);
			lkl_sys_unlink("/run/nx2-test-output.out");
		}
	}
	nx2_mutex_unlock(&lock);
	return status;
}
