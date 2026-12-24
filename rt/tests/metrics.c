/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Cumulative, including concurrent loaders. Durations are elapsed time
 * inside each operation and may overlap across threads. */
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <time.h>
#include "metrics.h"
#include "nx2host.h"
#include "nx2blk.h"

struct nx2_load_metrics nx2_load;

void nx2_test_metrics(struct nx2_blk *b, const char *phase)
{
	if (!getenv("NX2SIM_STATS"))
		return;
	struct nx2h_stats st;
	struct nx2_blk_stats io;
	struct timespec cpu = {0};
	nx2_blk_stats(b, &io);
	nx2h_stats(&st);
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu);
	const struct nx2h_info *info = nx2h_info();
	fprintf(stderr, "NX2SIM_STATS {\"phase\":\"%s\",\"profile\":\"%s\",\"cpu_ms\":%.3f,"
		"\"budget_bytes\":%" PRIu64 ",\"ram_bytes\":%" PRIu64 ",\"ram_peak_bytes\":%" PRIu64 ","
		"\"sysres_bytes\":%" PRIu64 ",\"sysres_peak_bytes\":%" PRIu64 ",\"sysres_limit_bytes\":%" PRIu64 ","
		"\"threads\":%d,\"threads_peak\":%d,\"images\":%d,\"images_peak\":%d,"
		"\"enomem\":%" PRIu64 ",\"eresource\":%" PRIu64 ",\"elimit\":%" PRIu64 ","
		"\"reads\":%" PRIu64 ",\"writes\":%" PRIu64 ",\"flushes\":%" PRIu64 ","
		"\"read_bytes\":%" PRIu64 ",\"write_bytes\":%" PRIu64 ",\"io_errors\":%" PRIu64 ","
		"\"cache_bytes\":%" PRIu64 ",\"cache_hits\":%" PRIu64 ",\"cache_misses\":%" PRIu64 ","
		"\"card_reads\":%" PRIu64 ",\"card_bytes\":%" PRIu64 ",\"card_requests\":%" PRIu64 ","
		"\"io_ms\":%.3f,\"delay_ms\":%.3f,\"elf_count\":%" PRIu64 ",\"elf_bytes\":%" PRIu64 ","
		"\"plan_hits\":%" PRIu64 ",\"plan_misses\":%" PRIu64 ",\"plan_bytes\":%" PRIu64 ","
		"\"ro_hits\":%" PRIu64 ",\"elf_read_ms\":%.3f,\"elf_scan_ms\":%.3f,\"elf_stage_ms\":%.3f,"
		"\"elf_map_ms\":%.3f,\"relro_ms\":%.3f,\"compose_ms\":%.3f}\n",
		phase, info->profile, cpu.tv_sec * 1000.0 + cpu.tv_nsec / 1e6,
		info->mem_avail_at_start, st.mem_used, st.mem_peak,
		st.sysres_used, st.sysres_peak, info->sysres_total,
		st.threads, st.threads_peak, st.image_maps, st.image_maps_peak,
		st.failures_enomem, st.failures_eresource, st.failures_elimit,
		io.reads, io.writes, io.flushes, io.rbytes, io.wbytes, io.errors,
		io.cache_size, io.hits, io.misses, io.card_reads, io.card_bytes, io.card_requests,
		io.service_ns / 1e6, io.delay_ns / 1e6, nx2_load.images, nx2_load.bytes,
		nx2_load.plan_hits, nx2_load.plan_misses, nx2_load.plan_bytes, nx2_load.ro_hits,
		nx2_load.read_ns / 1e6, nx2_load.scan_ns / 1e6, nx2_load.stage_ns / 1e6,
		nx2_load.map_ns / 1e6, nx2_load.relro_ns / 1e6, nx2_load.compose_ns / 1e6);
}
