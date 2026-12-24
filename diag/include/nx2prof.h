/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2prof - Ultra-lightweight boot & runtime performance profiler for NX2PC.
 *
 * Zero dedicated threads (<0.01% CPU overhead):
 *   - Records boot & app-launch milestones in a fixed RAM ring (O(1), lock-light).
 *   - Collects periodic 5-second resource/I/O/FPS/GPU/lock snapshots from the
 *     existing display loop or on guest demand (NX2_SYS_PROF_CTL).
 *   - Automatically writes a clear report to sdmc:/NX2Diagnostics/NX2PC/profile-<session>.txt
 *     at session exit and whenever requested via `nx2-prof save` or `NX2 Test`.
 */
#ifndef NX2PROF_H
#define NX2PROF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* NX2_SYS_PROF_CTL (0x4e5828L) sub-operations */
enum {
	NX2_PROF_OP_MARK    = 0,  /* arg1=const char *stage, arg2=const char *detail */
	NX2_PROF_OP_SUMMARY = 1,  /* arg1=char *buf, arg2=size_t len -> returns bytes written */
	NX2_PROF_OP_SAVE    = 2,  /* arg1=const char *optional_filename -> saves to diag dir */
	NX2_PROF_OP_SAMPLE  = 3,  /* force an immediate timeline snapshot */
};

struct nx2prof_sample_in {
	uint64_t mem_used_mib;
	uint64_t mem_free_mib;
	uint64_t mem_peak_mib;
	uint32_t threads;
	uint32_t threads_peak;
	uint32_t image_maps;
	uint32_t sysres_used_kib;
	uint64_t syscalls_total;
	uint64_t blk_reads;
	uint64_t blk_writes;
	uint64_t blk_hits;
	uint64_t blk_misses;
	uint64_t blk_card_bytes;
	uint64_t blk_cache_bytes;
	uint64_t kms_flips;
	uint64_t gpu_execs;
	uint64_t gpu_flushes;
	uint64_t gpu_submit_us;
	uint32_t mn_guest;
	uint32_t mn_guest_peak;
	uint32_t mn_parked;
	uint32_t mn_parked_peak;
	uint32_t mn_workers;
	uint32_t mn_workers_peak;
	uint64_t mn_parks_total;
};

/* Initialize profiler at boot (called right after nx2diag_open). */
void nx2prof_init(const char *version, const char *host_title, const char *profile);

/* Record a boot or runtime milestone with optional duration_ms (-1 if point event). */
void nx2prof_mark(const char *stage, int64_t dur_ms, const char *detail);

/* Record a slow lock/IO wait bottleneck (only waits >= threshold_us are counted). */
void nx2prof_note_wait(const char *name, uint64_t wait_us);

/* Record a periodic snapshot (called every ~5s from gfxmode loop or on demand). */
void nx2prof_record_sample(const struct nx2prof_sample_in *in);

/* Record active driver summary line (GPU/Audio/WLAN/RTC/USB). */
void nx2prof_set_driver(const char *key, const char *value);

/* Format a complete human-readable report into buf; returns bytes written. */
size_t nx2prof_format_report(char *buf, size_t size);

/* Write profile-<session>.txt (or custom filename) to dir; returns bytes or <0. */
long nx2prof_write_file(const char *dir, const char *session_id, const char *custom_name);

#ifdef __cplusplus
}
#endif
#endif
