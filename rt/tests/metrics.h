/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_TEST_METRICS_H
#define NX2_TEST_METRICS_H
#include <stdint.h>
#include <stdatomic.h>

struct nx2_blk;
struct nx2_load_metrics {
	_Atomic uint64_t plan_hits, plan_misses, plan_bytes, ro_hits;
	_Atomic uint64_t images, bytes, read_ns, scan_ns, stage_ns, map_ns, relro_ns, compose_ns;
};
extern struct nx2_load_metrics nx2_load;
void nx2_test_metrics(struct nx2_blk *b, const char *phase);
#endif
