/* SPDX-License-Identifier: GPL-2.0-or-later
 * NX2Diagnostics for NX2PC - permanent, persistent diagnostics.
 *
 * Directory: sdmc:/NX2Diagnostics/NX2PC/ on the console, any directory in
 * the sandbox. Line format (identical to the other NX2 applications):
 *
 *   18:03:12.345 +12.345 I elf 3002 loaded /usr/bin/bash base=0x... maps=1
 *
 * wall clock, seconds since start (monotonic), level (D I W E F),
 * component, code (see docs/DIAGNOSE.md), text.
 *
 * Files:
 *   session-<id>.log         one per start; continued in session-<id>.N.log
 *   active.session           present while a session runs (unclean-end marker)
 *   lastop                   fixed 512-byte record, synced for critical operations
 *   crash-<id>.txt           written at the next start for a session that ended
 *                            without nx2diag_close(): marker, last operation,
 *                            last lines of its log
 *
 * Never log passwords, tokens, cookies, page contents, typed text or file
 * contents. Callers pass sizes, counts, ids and error codes; everything that
 * comes from outside (library messages, paths) goes through
 * nx2diag_sanitize(), which nx2diag_log() also applies to every line.
 */
#ifndef NX2DIAG_H
#define NX2DIAG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum nx2diag_level { NX2D_DEBUG = 0, NX2D_INFO, NX2D_WARN, NX2D_ERROR, NX2D_FATAL };

/* Components. Code ranges per component: see docs/DIAGNOSE.md. */
enum nx2diag_comp {
	NX2C_BOOT = 0, NX2C_DIAG, NX2C_RES, NX2C_MEM, NX2C_CODE, NX2C_THREAD,
	NX2C_ELF, NX2C_SYS, NX2C_PROC, NX2C_SIG, NX2C_KERNEL, NX2C_FS, NX2C_BLK,
	NX2C_NET, NX2C_TIME, NX2C_GFX, NX2C_WL, NX2C_KWIN, NX2C_DBUS, NX2C_AUDIO,
	NX2C_INPUT, NX2C_PKG, NX2C_BRIDGE, NX2C_SHUTDOWN, NX2C_WATCHDOG, NX2C_CRASH,
	NX2C_SIM, NX2C_TEST, NX2C_COUNT
};

struct nx2diag_options {
	const char *directory;      /* created if missing */
	const char *app;            /* "NX2PC" */
	const char *version;        /* "0.1.0" */
	const char *build_id;       /* "0.1.0+<git>-dev" */
	const char *host_title;     /* host game title id as hex, or "sim:<profile>" */
	uint64_t file_cap;          /* bytes per session file before continuing (0: 2 MiB) */
	uint64_t dir_cap;           /* bytes of all logs and reports together (0: 64 MiB) */
	int min_level;              /* lines below are counted, not written (0: INFO, -1: DEBUG) */
	int echo_stderr;            /* also print to stderr (sandbox, PC tests) */
	int flush_interval_ms;      /* buffered lines reach the file at least this often (0: 1000) */
	int ops_to_log;             /* also append every nx2diag_op to the session log */
};

/* Result of nx2diag_open(): what the previous session left behind. */
struct nx2diag_previous {
	int unclean;                /* previous session ended without nx2diag_close() */
	char session_id[40];
	char last_op[512];          /* its last critical operation, if recorded */
	char report_path[512];      /* crash report written for it, or "" */
};

/* Opens the directory, starts a session, detects an unclean previous one.
 * Returns 0, or -1 when nothing can be written (logging then keeps working
 * in memory only: lines go to the ring buffer and stderr). */
int nx2diag_open(const struct nx2diag_options *opt, struct nx2diag_previous *prev);
/* Clean end: flushes, syncs, removes active.session. */
void nx2diag_close(const char *reason);
int nx2diag_is_open(void);
const char *nx2diag_session_id(void);
const char *nx2diag_session_path(void);
/* The session log from byte offset off (all parts as one stream), at most
 * max bytes, from memory: on Horizon a file open for writing cannot be
 * opened a second time, so the bridge reads this copy. Returns a malloc'd
 * buffer (free it; NULL when nothing is new, *len = 0) and the log's size
 * so far in *total. Reads below the oldest kept byte (32 MiB window) start
 * at that byte. */
char *nx2diag_log_copy(uint64_t off, size_t max, size_t *len, uint64_t *total);

void nx2diag_log(int level, int comp, int code, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));
/* Writes buffered lines; sync=1 also forces them onto the medium. */
void nx2diag_flush(int sync);

/* Every operation enters the RAM ring. Lifecycle operations sync immediately.
 * Runtime operations update lastop at most once per second until a forced
 * sync or crash. Set NX2_DIAG_SYNC_ALL_OPS=1 before open to sync every op. */
void nx2diag_op(int comp, int code, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

/* Crash path: static buffers only. Writes reason, detail and the ring of the
 * last lines to the session file and syncs. Does not return to normal
 * logging state assumptions (may be called with locks held: uses trylock). */
void nx2diag_crash(const char *reason, const char *detail);
/* One final line, also usable if a failed worker abandoned the log lock. */
void nx2diag_emergency(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Replaces sensitive parts and control characters, truncates. Returns out. */
char *nx2diag_sanitize(const char *in, char *out, size_t out_size);

/* Counters for the watchdog / bridge. */
struct nx2diag_stats {
	uint64_t lines_written, lines_dropped, lines_below_level;
	uint64_t write_errors, syncs, bytes_written, ops_recorded;
};
void nx2diag_get_stats(struct nx2diag_stats *st);

/* Copies the last lines (ring, newest last) into buf; returns length. */
size_t nx2diag_ring_snapshot(char *buf, size_t size);

/* Seconds since nx2diag_open, monotonic. */
double nx2diag_uptime(void);

const char *nx2diag_comp_name(int comp);

/* Fault injection for tests and the sandbox: make the next n writes fail
 * with errno err (0 clears). */
void nx2diag_inject_write_failures(int n, int err);

#define NX2_LOGD(c, code, ...) nx2diag_log(NX2D_DEBUG, NX2C_##c, code, __VA_ARGS__)
#define NX2_LOGI(c, code, ...) nx2diag_log(NX2D_INFO, NX2C_##c, code, __VA_ARGS__)
#define NX2_LOGW(c, code, ...) nx2diag_log(NX2D_WARN, NX2C_##c, code, __VA_ARGS__)
#define NX2_LOGE(c, code, ...) nx2diag_log(NX2D_ERROR, NX2C_##c, code, __VA_ARGS__)
#define NX2_LOGF(c, code, ...) nx2diag_log(NX2D_FATAL, NX2C_##c, code, __VA_ARGS__)
#define NX2_OP(c, code, ...) nx2diag_op(NX2C_##c, code, __VA_ARGS__)

#ifdef __cplusplus
}
#endif
#endif
