/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdatomic.h>
#include <stdio.h>
#include "nx2host.h"
#include "nx2hud.h"

static atomic_int mode = -1;
static atomic_flag busy = ATOMIC_FLAG_INIT;

int nx2_hud_mode(void)
{
	int m = atomic_load_explicit(&mode, memory_order_relaxed);
	return m < 0 ? HUD_OFF : m;
}

/* Once on entering graphics mode and on explicit changes only. A single
 * digit in place avoids an unlink/rename gap on the SD filesystem. */
int nx2_hud_control(uint64_t request)
{
	if (request != HUD_QUERY && request >= HUD_MODES)
		return -22;
	if (atomic_flag_test_and_set(&busy))
		return -16;
	char path[576];
	snprintf(path, sizeof(path), "%s/performance-hud.txt", nx2h_app_dir());
	int m = atomic_load(&mode);
	if (m < 0) {
		FILE *f = fopen(path, "rb");
		int c = f ? fgetc(f) : EOF;
		m = c >= '0' && c < '0' + HUD_MODES && fgetc(f) == EOF && !ferror(f) ? c - '0' : HUD_OFF;
		if (f)
			fclose(f);
		atomic_store(&mode, m);
	}
	if (request != HUD_QUERY && request != (uint64_t)m) {
		FILE *f = fopen(path, "wb");
		int ok = f && fputc('0' + (int)request, f) != EOF;
		if (f && fclose(f))
			ok = 0;
		m = ok ? (int)request : -5;
		if (ok)
			atomic_store(&mode, m);
	}
	atomic_flag_clear(&busy);
	return m;
}
