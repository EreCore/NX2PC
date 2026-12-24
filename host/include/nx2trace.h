/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_TRACE_H
#define NX2_TRACE_H
#include "nx2host.h"
#include <stdio.h>

/* Call only with host TLS, after leaving the fault classifier. */
static inline void nx2h_trace_format(char *buf, size_t cap, const struct nx2h_trace *t)
{
	if (!t->tid) {
		snprintf(buf, cap, "guest=unbound");
		return;
	}
	snprintf(buf, cap,
		 "pid=%d tid=%d exe=%.47s sys=%d sys_pc=%#llx vm=%d vm_pc=%#llx addr=%#llx len=%#llx arg=%#llx "
		 "vm_rc=%lld gpu=%.47s hostcall=%#llx guest_lr=%#llx",
		 t->pid, t->tid, t->exe, t->sys_nr, (unsigned long long)t->sys_pc, t->vm_nr,
		 (unsigned long long)t->vm_pc, (unsigned long long)t->addr, (unsigned long long)t->len,
		 (unsigned long long)t->arg, (long long)t->vm_result, t->gpu[0] ? t->gpu : "-",
		 (unsigned long long)t->gpu_fn, (unsigned long long)t->gpu_lr);
}
#endif
