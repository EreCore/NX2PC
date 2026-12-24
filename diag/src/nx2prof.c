/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2prof implementation: fixed-buffer, zero-thread boot & runtime profiler.
 */
#include "nx2prof.h"
#include "nx2diag.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_MARKS    96
#define MAX_SAMPLES  180   /* 15 minutes at 5 s interval (circular after that) */
#define MAX_WAITS    16
#define MAX_DRIVERS  12

struct mark_entry {
	double t_s;
	int64_t dur_ms;
	char stage[32];
	char detail[96];
};

struct wait_entry {
	char name[32];
	uint64_t count;
	uint64_t total_us;
	uint64_t max_us;
};

struct driver_entry {
	char key[24];
	char val[112];
};

struct sample_entry {
	double t_s;
	uint32_t fps_x10;
	uint32_t syscalls_per_s;
	struct nx2prof_sample_in s;
};

static pthread_mutex_t P_lock = PTHREAD_MUTEX_INITIALIZER;
static int P_inited;
static struct timespec P_t0;
static char P_version[32];
static char P_host[48];
static char P_profile[24];

static struct mark_entry P_marks[MAX_MARKS];
static unsigned P_mark_n;

static struct wait_entry P_waits[MAX_WAITS];
static unsigned P_wait_n;

static struct driver_entry P_drivers[MAX_DRIVERS];
static unsigned P_driver_n;

static struct sample_entry P_samples[MAX_SAMPLES];
static unsigned P_sample_head;
static unsigned P_sample_count;
static double P_last_t;
static uint64_t P_last_flips;
static uint64_t P_last_syscalls;

static double now_mono_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static double uptime_s(void)
{
	if (!P_inited)
		return nx2diag_uptime();
	return now_mono_s() - ((double)P_t0.tv_sec + P_t0.tv_nsec / 1e9);
}

void nx2prof_init(const char *version, const char *host_title, const char *profile)
{
	pthread_mutex_lock(&P_lock);
	clock_gettime(CLOCK_MONOTONIC, &P_t0);
	P_inited = 1;
	P_mark_n = 0;
	P_wait_n = 0;
	P_driver_n = 0;
	P_sample_head = 0;
	P_sample_count = 0;
	P_last_t = 0.0;
	P_last_flips = 0;
	P_last_syscalls = 0;
	snprintf(P_version, sizeof(P_version), "%s", version ? version : "?");
	snprintf(P_host, sizeof(P_host), "%s", host_title ? host_title : "?");
	snprintf(P_profile, sizeof(P_profile), "%s", profile ? profile : "?");
	pthread_mutex_unlock(&P_lock);
}

void nx2prof_mark(const char *stage, int64_t dur_ms, const char *detail)
{
	if (!stage || !*stage)
		return;
	pthread_mutex_lock(&P_lock);
	if (!P_inited) {
		clock_gettime(CLOCK_MONOTONIC, &P_t0);
		P_inited = 1;
	}
	if (P_mark_n < MAX_MARKS) {
		struct mark_entry *m = &P_marks[P_mark_n++];
		m->t_s = uptime_s();
		m->dur_ms = dur_ms;
		snprintf(m->stage, sizeof(m->stage), "%.31s", stage);
		snprintf(m->detail, sizeof(m->detail), "%.95s", detail ? detail : "");
	}
	pthread_mutex_unlock(&P_lock);
}

void nx2prof_note_wait(const char *name, uint64_t wait_us)
{
	if (!name || !*name || wait_us < 1000) /* Ignore sub-ms waits for zero overhead */
		return;
	pthread_mutex_lock(&P_lock);
	struct wait_entry *w = NULL;
	for (unsigned i = 0; i < P_wait_n; i++) {
		if (!strcmp(P_waits[i].name, name)) {
			w = &P_waits[i];
			break;
		}
	}
	if (!w && P_wait_n < MAX_WAITS) {
		w = &P_waits[P_wait_n++];
		memset(w, 0, sizeof(*w));
		snprintf(w->name, sizeof(w->name), "%.31s", name);
	}
	if (w) {
		w->count++;
		w->total_us += wait_us;
		if (wait_us > w->max_us)
			w->max_us = wait_us;
	}
	pthread_mutex_unlock(&P_lock);
}

void nx2prof_set_driver(const char *key, const char *value)
{
	if (!key || !*key)
		return;
	pthread_mutex_lock(&P_lock);
	struct driver_entry *d = NULL;
	for (unsigned i = 0; i < P_driver_n; i++) {
		if (!strcmp(P_drivers[i].key, key)) {
			d = &P_drivers[i];
			break;
		}
	}
	if (!d && P_driver_n < MAX_DRIVERS) {
		d = &P_drivers[P_driver_n++];
		memset(d, 0, sizeof(*d));
		snprintf(d->key, sizeof(d->key), "%.23s", key);
	}
	if (d)
		snprintf(d->val, sizeof(d->val), "%.111s", value ? value : "-");
	pthread_mutex_unlock(&P_lock);
}

void nx2prof_record_sample(const struct nx2prof_sample_in *in)
{
	if (!in)
		return;
	pthread_mutex_lock(&P_lock);
	if (!P_inited) {
		clock_gettime(CLOCK_MONOTONIC, &P_t0);
		P_inited = 1;
	}
	double t = uptime_s();
	uint32_t fps_x10 = 0, sc_s = 0;
	if (P_sample_count > 0 && t > P_last_t + 0.05) {
		double dt = t - P_last_t;
		if (in->kms_flips >= P_last_flips)
			fps_x10 = (uint32_t)(((in->kms_flips - P_last_flips) * 10.0) / dt + 0.5);
		if (in->syscalls_total >= P_last_syscalls)
			sc_s = (uint32_t)((in->syscalls_total - P_last_syscalls) / dt + 0.5);
	}
	P_last_t = t;
	P_last_flips = in->kms_flips;
	P_last_syscalls = in->syscalls_total;

	struct sample_entry *e = &P_samples[P_sample_head];
	e->t_s = t;
	e->fps_x10 = fps_x10;
	e->syscalls_per_s = sc_s;
	e->s = *in;
	P_sample_head = (P_sample_head + 1) % MAX_SAMPLES;
	if (P_sample_count < MAX_SAMPLES)
		P_sample_count++;
	pthread_mutex_unlock(&P_lock);
}

#define APPEND(...) do { \
	if (pos < size) { \
		int _n = snprintf(buf + pos, size - pos, __VA_ARGS__); \
		if (_n > 0) pos += ((size_t)_n < size - pos) ? (size_t)_n : (size - pos - 1); \
	} \
} while (0)

size_t nx2prof_format_report(char *buf, size_t size)
{
	if (!buf || size < 64)
		return 0;
	size_t pos = 0;
	pthread_mutex_lock(&P_lock);
	double up = uptime_s();
	APPEND("=== NX2PC Background Profiler Report ===\n");
	APPEND("Version: %s | Host: %s | Profile: %s | Uptime: %.2f s\n\n",
	       P_version[0] ? P_version : NX2_VERSION,
	       P_host[0] ? P_host : "?",
	       P_profile[0] ? P_profile : "?",
	       up);

	APPEND("[1] Active Drivers & Hardware\n");
	if (P_driver_n == 0) {
		APPEND("  (none recorded yet)\n");
	} else {
		for (unsigned i = 0; i < P_driver_n; i++)
			APPEND("  %-14s: %s\n", P_drivers[i].key, P_drivers[i].val);
	}

	APPEND("\n[2] Boot & Milestone Timings (%u events)\n", P_mark_n);
	for (unsigned i = 0; i < P_mark_n; i++) {
		const struct mark_entry *m = &P_marks[i];
		if (m->dur_ms >= 0)
			APPEND("  +%7.3fs  %-22s  %6lld ms  %s\n",
			       m->t_s, m->stage, (long long)m->dur_ms, m->detail);
		else
			APPEND("  +%7.3fs  %-22s            %s\n",
			       m->t_s, m->stage, m->detail);
	}

	APPEND("\n[3] Bottlenecks & Slow Waits (>= 1 ms)\n");
	if (P_wait_n == 0) {
		APPEND("  No slow waits (>= 1 ms) recorded.\n");
	} else {
		for (unsigned i = 0; i < P_wait_n; i++) {
			const struct wait_entry *w = &P_waits[i];
			APPEND("  %-24s  count=%-6llu  total=%7.1f ms  max=%6.2f ms\n",
			       w->name, (unsigned long long)w->count,
			       w->total_us / 1000.0, w->max_us / 1000.0);
		}
	}

	if (P_sample_count > 0) {
		unsigned last_idx = (P_sample_head + MAX_SAMPLES - 1) % MAX_SAMPLES;
		const struct sample_entry *ls = &P_samples[last_idx];
		uint64_t tot_blk = ls->s.blk_hits + ls->s.blk_misses;
		double hit_pct = tot_blk ? (100.0 * (double)ls->s.blk_hits / (double)tot_blk) : 0.0;
		APPEND("\n[4] Latest Resource & I/O Snapshot (+%.1fs)\n", ls->t_s);
		APPEND("  RAM: used=%llu MiB, peak=%llu MiB, free=%llu MiB\n",
		       (unsigned long long)ls->s.mem_used_mib,
		       (unsigned long long)ls->s.mem_peak_mib,
		       (unsigned long long)ls->s.mem_free_mib);
		APPEND("  Threads: active=%u, peak=%u | Images: %u | SysRes: %u KiB\n",
		       ls->s.threads, ls->s.threads_peak, ls->s.image_maps, ls->s.sysres_used_kib);
		if (ls->s.mn_guest_peak || ls->s.mn_workers_peak) {
			APPEND("  M:N Thread Pool: guest=%u (peak=%u), parked=%u (peak=%u), pool_workers=%u (peak=%u), parks=%llu\n",
			       ls->s.mn_guest, ls->s.mn_guest_peak, ls->s.mn_parked, ls->s.mn_parked_peak,
			       ls->s.mn_workers, ls->s.mn_workers_peak, (unsigned long long)ls->s.mn_parks_total);
		}
		APPEND("  SD Block Cache: size=%llu MiB, hit-rate=%.1f%% (%llu hits / %llu misses), card_read=%.1f MiB\n",
		       (unsigned long long)(ls->s.blk_cache_bytes >> 20), hit_pct,
		       (unsigned long long)ls->s.blk_hits, (unsigned long long)ls->s.blk_misses,
		       ls->s.blk_card_bytes / (1024.0 * 1024.0));
		APPEND("  Graphics/GPU: flips=%llu, fps=%.1f, gpu_execs=%llu, gpu_flushes=%llu, submit_ms=%.1f\n",
		       (unsigned long long)ls->s.kms_flips, ls->fps_x10 / 10.0,
		       (unsigned long long)ls->s.gpu_execs, (unsigned long long)ls->s.gpu_flushes,
		       ls->s.gpu_submit_us / 1000.0);

		APPEND("\n[5] Timeline (%u samples)\n", P_sample_count);
		APPEND("  T(s)    RAM(MiB)  Thr(Pk)  Hit%%   SD(MiB)  FPS   Sys/s    GPU_Ex\n");
		unsigned start = (P_sample_count < MAX_SAMPLES) ? 0 : P_sample_head;
		for (unsigned i = 0; i < P_sample_count; i++) {
			const struct sample_entry *e = &P_samples[(start + i) % MAX_SAMPLES];
			uint64_t tb = e->s.blk_hits + e->s.blk_misses;
			double hp = tb ? (100.0 * (double)e->s.blk_hits / (double)tb) : 0.0;
			APPEND("  %6.1f  %8llu  %3u/%-3u  %5.1f  %7.1f  %4.1f  %7u  %llu\n",
			       e->t_s, (unsigned long long)e->s.mem_used_mib,
			       e->s.threads, e->s.threads_peak, hp,
			       e->s.blk_card_bytes / (1024.0 * 1024.0),
			       e->fps_x10 / 10.0, e->syscalls_per_s,
			       (unsigned long long)e->s.gpu_execs);
		}
	}
	pthread_mutex_unlock(&P_lock);
	return pos;
}

long nx2prof_write_file(const char *dir, const char *session_id, const char *custom_name)
{
	if (!dir || !*dir)
		return -22;
	char *buf = malloc(128 * 1024);
	if (!buf)
		return -12;
	size_t n = nx2prof_format_report(buf, 128 * 1024);
	char path[512], tmp[528];
	if (custom_name && *custom_name)
		snprintf(path, sizeof(path), "%s/%s", dir, custom_name);
	else
		snprintf(path, sizeof(path), "%s/profile-%s.txt", dir,
			 (session_id && *session_id) ? session_id : "latest");
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) {
		free(buf);
		return -5;
	}
	size_t w = n ? fwrite(buf, 1, n, f) : 0;
	fflush(f);
	fclose(f);
	free(buf);
	if (w != n) {
		remove(tmp);
		return -5;
	}
	remove(path);
	if (rename(tmp, path) != 0) {
		remove(tmp);
		return -5;
	}
	NX2_LOGI(DIAG, 2460, "profiler report written: %s (%zu B)", path, n);
	return (long)n;
}
