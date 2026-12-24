/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../horizon/exit_policy.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static volatile uint32_t workers;
static int elapsed, finish_at;
static int count(void) { return workers; }
static void advance(int ms)
{
	elapsed += ms;
	if (elapsed >= finish_at)
		workers = 0;
}

int main(void)
{
	workers = 3;
	finish_at = 16000;
	int left = nx2_wait_workers(15000, count, advance);
	CHECK(elapsed == 15000 && left == 3 && !nx2_emergency_handoff(left, 0, 0, 0, 0));
	uint64_t token = 7;
	nx2_worker_leave(&token, &workers);
	nx2_worker_leave(&token, &workers);
	CHECK(!token && workers == 2);
	CHECK(!nx2_wait_workers(3100, count, advance) && elapsed == 16000);
	CHECK(!nx2_emergency_handoff(0, 1, 0, 0, 0));
	CHECK(!nx2_emergency_handoff(0, 0, 795, 0, 0));
	CHECK(!nx2_emergency_handoff(0, 0, 0, 1, 0));
	CHECK(!nx2_emergency_handoff(0, 0, 0, 0, 1));
	CHECK(!nx2_emergency_handoff(0, 0, -1, 0, 0));
	CHECK(nx2_emergency_handoff(0, 0, 0, 0, 0));
	CHECK(!nx2_forced_release(1, 3) && !nx2_forced_release(0, 0));
	CHECK(nx2_forced_release(1, 0));
	CHECK(nx2_clean_loader_handoff(0, 0, 0));
	CHECK(!nx2_clean_loader_handoff(1, 0, 0));
	CHECK(!nx2_clean_loader_handoff(0, 1, 0));
	CHECK(!nx2_clean_loader_handoff(0, 0, 1));
	CHECK(!nx2_clean_loader_handoff(1, 2, 1));
	return 0;
}
