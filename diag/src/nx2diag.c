/* SPDX-License-Identifier: GPL-2.0-or-later
 * NX2Diagnostics implementation. Portable C11 + POSIX file API and pthreads,
 * which both glibc (sandbox) and libounce/newlib (Horizon, sdmc devoptab)
 * provide. No thread of its own: lines are flushed when the buffer fills,
 * at once for warnings of critical components and every error, and at the
 * flush interval on the next call (the runtime's watchdog calls
 * nx2diag_flush() as well).
 */
#include "nx2diag.h"
#include "nx2flight.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BUF_SIZE (64 * 1024)
#define BUF_FLUSH_AT (48 * 1024)
#define LINE_MAX_LEN 1024
#define RING_LINES 96
#define RING_LINE_LEN NX2F_NOTE_BYTES
#define LASTOP_SIZE 512
#define TAIL_BYTES 12288

static const char *const comp_names[NX2C_COUNT] = {
	"boot", "diag", "res", "mem", "code", "thread", "elf", "sys", "proc", "sig",
	"kernel", "fs", "blk", "net", "time", "gfx", "wl", "kwin", "dbus", "audio",
	"input", "pkg", "bridge", "shutdown", "watchdog", "crash", "sim", "test",
};
static const char level_chars[] = "DIWEF";

static struct {
	pthread_mutex_t lock;
	int open;
	int fd;              /* current session file, -1 if none */
	int lastop_fd;
	int sync_all_ops, lastop_pending, lastop_unsynced;
	char lastop[LASTOP_SIZE];
	double lastop_write;
	char dir[384];
	char session_id[40];
	char path[512];
	int part;            /* continuation number */
	uint64_t file_bytes;
	uint64_t file_cap, dir_cap;
	int min_level, echo, flush_ms, ops_to_log;
	char buf[BUF_SIZE];
	size_t buf_len;
	struct timespec t0;
	double last_flush;
	char ring[RING_LINES][RING_LINE_LEN];
	unsigned ring_next;
	struct nx2diag_stats st;
	int inject_fail, inject_errno;
	int in_crash;        /* crash path: no allocation, no mirror */
	char app[32], version[32], build[64], host[64];
} D = { .lock = PTHREAD_MUTEX_INITIALIZER, .fd = -1, .lastop_fd = -1 };

/* In-memory copy of everything written to the session log (all parts),
 * for the bridge's LOG. Horizon's file system refuses a second open of a
 * file that is open for writing: on the console the live log could neither
 * be opened nor listed (LOG answered "not found", session 36). Offsets
 * count the whole session. Bounded: beyond MIRROR_CAP the oldest half is
 * dropped and reads below the kept base start at the base. Under D.lock. */
#define MIRROR_CAP (32u << 20)
static struct {
	char *p;
	size_t len, cap;
	uint64_t base;   /* session offset of p[0] */
} M;

static void mirror_add(const void *b, size_t n)
{
	if (!n)
		return;
	if (D.in_crash) {
		/* no allocation here (the crash may be inside malloc): the crash
		 * lines reach follow only if they fit in what is there */
		if (D.in_crash == 1 && M.p && M.len + n <= M.cap) {
			memcpy(M.p + M.len, b, n);
			M.len += n;
		}
		return;
	}
	if (M.len + n > M.cap && M.cap < MIRROR_CAP) {
		size_t want = M.cap ? M.cap : (256u << 10);
		while (want < M.len + n && want < MIRROR_CAP)
			want *= 2;
		if (want > MIRROR_CAP)
			want = MIRROR_CAP;
		char *np = realloc(M.p, want);
		if (np) {
			M.p = np;
			M.cap = want;
		}
	}
	if (M.len + n > M.cap) {
		/* full, or no memory for more: keep the newest part */
		size_t keep = M.cap / 2 > n ? M.cap / 2 - n : 0;
		if (keep > M.len)
			keep = M.len;
		if (M.p && keep)
			memmove(M.p, M.p + (M.len - keep), keep);
		M.base += M.len - keep;
		M.len = keep;
		if (n > M.cap) {   /* cannot hold even this */
			M.base += n;
			return;
		}
	}
	memcpy(M.p + M.len, b, n);
	M.len += n;
}

const char *nx2diag_comp_name(int comp)
{
	return comp >= 0 && comp < NX2C_COUNT ? comp_names[comp] : "?";
}

static double mono_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + t.tv_nsec / 1e9;
}

double nx2diag_uptime(void)
{
	return mono_now() - ((double)D.t0.tv_sec + D.t0.tv_nsec / 1e9);
}

/* ---------- low-level I/O with fault injection ---------- */

static ssize_t do_write(int fd, const void *p, size_t n)
{
	if (D.inject_fail > 0) {
		D.inject_fail--;
		errno = D.inject_errno ? D.inject_errno : EIO;
		return -1;
	}
	size_t done = 0;
	while (done < n) {
		ssize_t r = write(fd, (const char *)p + done, n - done);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		done += (size_t)r;
	}
	return (ssize_t)done;
}

void nx2diag_inject_write_failures(int n, int err)
{
	pthread_mutex_lock(&D.lock);
	D.inject_fail = n;
	D.inject_errno = err;
	pthread_mutex_unlock(&D.lock);
}

static int mkdirs(const char *path)
{
	char tmp[512];
	size_t n = strlen(path);
	if (n >= sizeof(tmp))
		return -1;
	memcpy(tmp, path, n + 1);
	for (char *p = tmp + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = 0;
		if (p[-1] != ':' && mkdir(tmp, 0755) < 0 && errno != EEXIST)
			return -1;
		*p = '/';
	}
	if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
		return -1;
	return 0;
}

static void join(char *out, size_t size, const char *name)
{
	snprintf(out, size, "%s/%s", D.dir, name);
}

static int read_file(const char *path, char *out, size_t size, size_t tail)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	off_t end = lseek(fd, 0, SEEK_END);
	off_t start = 0;
	if (tail && end > (off_t)tail)
		start = end - (off_t)tail;
	lseek(fd, start, SEEK_SET);
	size_t got = 0;
	while (got + 1 < size) {
		ssize_t r = read(fd, out + got, size - 1 - got);
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	out[got] = 0;
	close(fd);
	return (int)got;
}

/* ---------- sanitizer ---------- */


/* ASCII character classes without the C library's ctype/locale functions:
 * the crash report runs in a fault handler, where the thread pointer can
 * still be the guest program's, so the runtime's thread-local locale tables
 * behind a_alpha() & co. are out of reach (sandbox: a guest fault became a
 * second fault inside the report, and no crash file was written). */
static int a_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int a_digit(int c) { return c >= '0' && c <= '9'; }
static int a_alnum(int c) { return a_alpha(c) || a_digit(c); }
static int a_lower(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
static int a_ncaseeq(const char *s, const char *lower_word, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (a_lower((unsigned char)s[i]) != lower_word[i])
			return 0;
	return 1;
}

static int key_is_secret(const char *k, size_t n)
{
	static const char *const keys[] = {
		"password", "passwd", "pass", "pwd", "token", "secret", "auth",
		"authorization", "cookie", "session_key", "key", "psk", "bearer",
		"credential", "pin", "otp", "sid",
	};
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		size_t kl = strlen(keys[i]);
		if (n < kl)
			continue;
		/* key ends with the secret word: "access_token", "X-Auth" ... */
		const char *tailp = k + n - kl;
		size_t j = 0;
		while (j < kl && a_lower((unsigned char)tailp[j]) == keys[i][j])
			j++;
		if (j == kl && (n == kl || !a_alnum((unsigned char)tailp[-1]) ||
				!strcmp(keys[i], "token") || !strcmp(keys[i], "secret")))
			return 1;
	}
	return 0;
}

char *nx2diag_sanitize(const char *in, char *out, size_t out_size)
{
	size_t o = 0;
	if (!out_size)
		return out;
	if (!in)
		in = "(null)";
#define PUT(ch) do { if (o + 1 < out_size) out[o++] = (ch); } while (0)
#define PUTS(s) do { for (const char *q_ = (s); *q_; q_++) PUT(*q_); } while (0)
	for (size_t i = 0; in[i];) {
		unsigned char c = (unsigned char)in[i];
		/* key=value / key: value / "key":"value" with a secret key */
		if (a_alpha(c) && (i == 0 || !a_alnum((unsigned char)in[i - 1]))) {
			size_t k = i;
			while (a_alnum((unsigned char)in[k]) || in[k] == '_' || in[k] == '-')
				k++;
			size_t v = k;
			if (in[v] == '"')
				v++;
			if ((in[v] == '=' || in[v] == ':') && key_is_secret(in + i, k - i)) {
				for (size_t j = i; j <= v; j++)
					PUT(in[j]);
				v++;
				while (in[v] == ' ' || in[v] == '"')
					v++;
				/* "Authorization: Bearer xyz": the scheme word goes too */
				if (a_ncaseeq(in + v, "bearer ", 7) || a_ncaseeq(in + v, "basic ", 6) ||
				    a_ncaseeq(in + v, "digest ", 7)) {
					while (in[v] && in[v] != ' ')
						v++;
					v++;
				}
				while (in[v] && in[v] != '&' && in[v] != ';' && in[v] != ',' &&
				       in[v] != '"' && in[v] != '\n' && in[v] != ' ')
					v++;
				PUTS("***");
				i = v;
				continue;
			}
		}
		/* URLs: keep scheme, host and path, drop query and fragment */
		if (c == '?' || c == '#') {
			const char *s = in + i;
			int in_url = 0;
			for (const char *b = s; b > in && b[-1] != ' '; b--)
				if (b - in >= 3 && !strncmp(b - 3, "://", 3)) {
					in_url = 1;
					break;
				}
			if (in_url) {
				PUTS("?…");
				while (in[i] && in[i] != ' ' && in[i] != '"' && in[i] != '\n')
					i++;
				continue;
			}
		}
		/* Personal files: /home/<user>/<not hidden>... -> /home/<user>/<…> */
		if (c == '/' && !strncmp(in + i, "/home/", 6)) {
			size_t u = i + 6;
			while (in[u] && in[u] != '/' && in[u] != ' ')
				u++;
			if (in[u] == '/' && in[u + 1] && in[u + 1] != '.' && in[u + 1] != ' ') {
				for (size_t j = i; j <= u; j++)
					PUT(in[j]);
				PUTS("<…>");
				i = u + 1;
				while (in[i] && in[i] != ' ' && in[i] != '"' && in[i] != '\n')
					i++;
				continue;
			}
		}
		/* Long opaque blobs (tokens, keys): 32+ chars of base64/hex alphabet
		 * with both letters and digits. */
		if (a_alnum(c) && (i == 0 || !a_alnum((unsigned char)in[i - 1]))) {
			size_t e = i;
			int digits = 0, alpha = 0;
			while (a_alnum((unsigned char)in[e]) || in[e] == '+' || in[e] == '/' ||
			       in[e] == '_' || in[e] == '-' || (in[e] == '=' && (in[e + 1] == '=' || !a_alnum((unsigned char)in[e + 1])))) {
				digits |= a_digit((unsigned char)in[e]) != 0;
				alpha |= a_alpha((unsigned char)in[e]) != 0;
				e++;
			}
			if (e - i >= 32 && digits && alpha) {
				int slash = 0;
				for (size_t j = i; j < e; j++)
					slash |= in[j] == '/';
				if (!slash) {   /* paths are not blobs */
					char tmp[32];
					snprintf(tmp, sizeof(tmp), "<blob:%zu>", e - i);
					PUTS(tmp);
					i = e;
					continue;
				}
			}
		}
		if (c == '\t')
			PUT(' ');
		else if (c < 0x20 || c == 0x7f)
			PUT('?');
		else
			PUT((char)c);
		i++;
	}
	out[o] = 0;
	return out;
#undef PUT
#undef PUTS
}

/* ---------- files ---------- */

static int open_session_file(void)
{
	if (D.part == 0)
		snprintf(D.path, sizeof(D.path), "%s/session-%s.log", D.dir, D.session_id);
	else
		snprintf(D.path, sizeof(D.path), "%s/session-%s.%d.log", D.dir, D.session_id, D.part);
	D.fd = open(D.path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	D.file_bytes = 0;
	return D.fd < 0 ? -1 : 0;
}

struct entry { char name[128]; uint64_t size; };

/* the part after "session-" / "crash-": the zero-padded number comes first */
static const char *entry_id(const char *name) { return name + (name[0] == 's' ? 8 : 6); }

/* The oldest session first, and of each one its crash report last. By the
 * whole name all reports came before all logs: with a full folder a report
 * was deleted by the start that had just written it (session 20). */
static int cmp_entry(const void *a, const void *b)
{
	const char *x = ((const struct entry *)a)->name, *y = ((const struct entry *)b)->name;
	int r = strncmp(entry_id(x), entry_id(y), 6);
	if (!r)
		r = (x[0] == 'c') - (y[0] == 'c');
	return r ? r : strcmp(x, y);
}

/* Deletes the oldest logs and reports beyond dir_cap. Session ids start with a
 * zero-padded sequence number, so name order is age order even when the
 * console clock is wrong. Never deletes the current session. */
static void prune(void)
{
	DIR *d = opendir(D.dir);
	if (!d)
		return;
	struct entry *e = NULL;
	size_t n = 0, cap = 0;
	uint64_t total = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (strncmp(de->d_name, "session-", 8) && strncmp(de->d_name, "crash-", 6))
			continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 64;
			struct entry *ne = realloc(e, cap * sizeof(*e));
			if (!ne)
				break;
			e = ne;
		}
		snprintf(e[n].name, sizeof(e[n].name), "%s", de->d_name);
		char p[600];
		snprintf(p, sizeof(p), "%s/%s", D.dir, de->d_name);
		struct stat sb;
		e[n].size = stat(p, &sb) == 0 ? (uint64_t)sb.st_size : 0;
		total += e[n].size;
		n++;
	}
	closedir(d);
	if (e)
		qsort(e, n, sizeof(*e), cmp_entry);
	for (size_t i = 0; i < n && total > D.dir_cap; i++) {
		const char *id = entry_id(e[i].name);
		if (!strncmp(id, D.session_id, strlen(D.session_id)))
			continue;
		char p[600];
		snprintf(p, sizeof(p), "%s/%s", D.dir, e[i].name);
		if (unlink(p) == 0)
			total -= e[i].size;
	}
	free(e);
}

static unsigned next_sequence(void)
{
	char p[512], b[32] = {0};
	join(p, sizeof(p), "sequence");
	unsigned seq = 0;
	if (read_file(p, b, sizeof(b), 0) > 0)
		seq = (unsigned)strtoul(b, NULL, 10);
	seq++;
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		int n = snprintf(b, sizeof(b), "%u\n", seq);
		if (do_write(fd, b, (size_t)n) < 0)
			D.st.write_errors++;
		fsync(fd);
		close(fd);
	}
	return seq;
}

/* ---------- buffered writing (lock held) ---------- */

static void write_lastop_locked(int sync)
{
	if (D.lastop_fd < 0)
		return;
	if (D.lastop_pending) {
		D.lastop_write = mono_now();
		if (lseek(D.lastop_fd, 0, SEEK_SET) < 0 ||
		    do_write(D.lastop_fd, D.lastop, sizeof(D.lastop)) < 0) {
			D.st.write_errors++;
			return;
		}
		D.lastop_pending = 0;
		D.lastop_unsynced = 1;
	}
	if (sync && D.lastop_unsynced) {
		if (fsync(D.lastop_fd) < 0)
			D.st.write_errors++;
		else
			D.lastop_unsynced = 0;
	}
}

static int flush_due(void)
{
	return D.buf_len >= BUF_FLUSH_AT || mono_now() - D.last_flush >= D.flush_ms / 1000.0;
}

static void flush_locked(int sync)
{
	if (D.fd >= 0 && D.buf_len) {
		mirror_add(D.buf, D.buf_len);
		if (do_write(D.fd, D.buf, D.buf_len) < 0) {
			D.st.write_errors++;
			D.st.lines_dropped++;
		} else {
			D.st.bytes_written += D.buf_len;
			D.file_bytes += D.buf_len;
		}
	}
	D.buf_len = 0;
	if (sync && D.fd >= 0) {
		fsync(D.fd);
		D.st.syncs++;
	}
	D.last_flush = mono_now();
	if (D.fd >= 0 && D.file_bytes >= D.file_cap) {
		fsync(D.fd);
		close(D.fd);
		D.fd = -1;
		D.part++;
		if (open_session_file() < 0)
			D.st.write_errors++;
		prune();
	}
}

static void ring_put(const char *line, size_t len)
{
	char *slot = D.ring[D.ring_next++ % RING_LINES];
	if (len >= RING_LINE_LEN)
		len = RING_LINE_LEN - 1;
	memcpy(slot, line, len);
	slot[len] = 0;
	if (len && slot[len - 1] == '\n')
		slot[len - 1] = 0;
}

static size_t format_prefix(char *out, size_t size, int level, int comp, int code)
{
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	/* Integer uptime formatting avoids glibc __printf_fp_l_buffer(), which
	 * dereferences host TLS (_NL_CURRENT) and faults inside a guest-TLS
	 * signal handler (on_fault -> nx2diag_crash). */
	long long ms = D.open ? (long long)(nx2diag_uptime() * 1000.0 + 0.5) : 0;
	char sign = ms < 0 ? '-' : '+';
	if (ms < 0)
		ms = -ms;
	int n = snprintf(out, size, "%02d:%02d:%02d.%03ld %c%lld.%03lld %c %s %d ",
			 tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L,
			 sign, ms / 1000, ms % 1000,
			 level_chars[level < 0 ? 0 : level > 4 ? 4 : level],
			 nx2diag_comp_name(comp), code);
	return n < 0 ? 0 : (size_t)n;
}

static void emit_locked(int level, int comp, int code, const char *text)
{
	char line[LINE_MAX_LEN + 128];
	char clean[LINE_MAX_LEN];
	nx2diag_sanitize(text, clean, sizeof(clean));
	size_t n = format_prefix(line, sizeof(line), level, comp, code);
	n += (size_t)snprintf(line + n, sizeof(line) - n, "%s\n", clean);
	if (n >= sizeof(line))
		n = sizeof(line) - 1;
	ring_put(line, n);
	if (D.echo)
		fwrite(line, 1, n, stderr);
	if (D.fd < 0) {
		/* no file: the bridge can still read the line */
		if (D.open)
			mirror_add(line, n);
		D.st.lines_dropped++;
		return;
	}
	if (D.buf_len + n > BUF_SIZE)
		flush_locked(0);
	memcpy(D.buf + D.buf_len, line, n);
	D.buf_len += n;
	D.st.lines_written++;
	/* Expected W^X policy refusals happen routinely during Qt/Gecko JIT setup;
	 * avoid blocking D.lock on synchronous SD fsync() for them mid-frame. */
	int wx_warn = comp == NX2C_MEM &&
		      (code == 3021 || code == 3026 || code == 3028 || code == 3029 || code == 3082);
	int critical = level >= NX2D_ERROR ||
		(!wx_warn && level == NX2D_WARN &&
		 (comp == NX2C_RES || comp == NX2C_MEM || comp == NX2C_CODE ||
		  comp == NX2C_THREAD || comp == NX2C_SHUTDOWN || comp == NX2C_BLK));
	if (critical)
		flush_locked(1);
	else if (flush_due())
		flush_locked(0);
}

/* ---------- public API ---------- */

static void write_crash_report(struct nx2diag_previous *prev, const char *marker)
{
	char p[512], log[512];
	const char *id = strstr(marker, "id=");
	if (!id)
		return;
	sscanf(id + 3, "%39s", prev->session_id);
	prev->unclean = 1;

	char lastop[LASTOP_SIZE + 1] = {0};
	join(p, sizeof(p), "lastop");
	if (read_file(p, lastop, sizeof(lastop), 0) > 0) {
		/* only if it belongs to that session */
		if (strstr(lastop, prev->session_id)) {
			char *nl = strchr(lastop, '\n');
			snprintf(prev->last_op, sizeof(prev->last_op), "%.*s", (int)sizeof(prev->last_op) - 1,
				 nl ? nl + 1 : lastop);
			nl = strchr(prev->last_op, '\n');
			if (nl)
				*nl = 0;
		}
	}
	/* newest part of its log */
	int part = 0;
	snprintf(log, sizeof(log), "%s/session-%s.log", D.dir, prev->session_id);
	for (int i = 1; i < 1000; i++) {
		char q[512];
		struct stat sb;
		snprintf(q, sizeof(q), "%s/session-%s.%d.log", D.dir, prev->session_id, i);
		if (stat(q, &sb) != 0)
			break;
		part = i;
		snprintf(log, sizeof(log), "%s", q);
	}
	static char tail[TAIL_BYTES + 1];
	int tl = read_file(log, tail, sizeof(tail), TAIL_BYTES);

	snprintf(prev->report_path, sizeof(prev->report_path), "%s/crash-%s.txt", D.dir,
		 prev->session_id);
	int fd = open(prev->report_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		prev->report_path[0] = 0;
		return;
	}
	char head[1536];
	int n = snprintf(head, sizeof(head),
			 "NX2PC – Unexpected session exit\n"
			 "Detected at start of session: %s\n"
			 "Previous session marker:\n%s\n"
			 "Last critical operation: %s\n"
			 "Log: %s (part %d), last %d bytes:\n"
			 "----------------------------------------\n",
			 D.session_id, marker, prev->last_op[0] ? prev->last_op : "(none recorded)",
			 log, part, tl > 0 ? tl : 0);
	if (do_write(fd, head, (size_t)n) < 0 || (tl > 0 && do_write(fd, tail, (size_t)tl) < 0))
		D.st.write_errors++;
	fsync(fd);
	close(fd);
}

int nx2diag_open(const struct nx2diag_options *opt, struct nx2diag_previous *prev_out)
{
	struct nx2diag_previous prev_local;
	struct nx2diag_previous *prev = prev_out ? prev_out : &prev_local;
	memset(prev, 0, sizeof(*prev));

	pthread_mutex_lock(&D.lock);
	if (D.open) {
		pthread_mutex_unlock(&D.lock);
		return 0;
	}
	clock_gettime(CLOCK_MONOTONIC, &D.t0);
	D.last_flush = mono_now();
	snprintf(D.dir, sizeof(D.dir), "%s", opt->directory);
	snprintf(D.app, sizeof(D.app), "%s", opt->app ? opt->app : "NX2PC");
	snprintf(D.version, sizeof(D.version), "%s", opt->version ? opt->version : "?");
	snprintf(D.build, sizeof(D.build), "%s", opt->build_id ? opt->build_id : "?");
	snprintf(D.host, sizeof(D.host), "%s", opt->host_title ? opt->host_title : "?");
	D.file_cap = opt->file_cap ? opt->file_cap : (2u << 20);
	D.dir_cap = opt->dir_cap ? opt->dir_cap : (64u << 20);
	D.min_level = opt->min_level < 0 ? NX2D_DEBUG : opt->min_level ? opt->min_level : NX2D_INFO;
	D.echo = opt->echo_stderr;
	D.flush_ms = opt->flush_interval_ms > 0 ? opt->flush_interval_ms : 1000;
	D.ops_to_log = opt->ops_to_log;
	const char *sync_all = getenv("NX2_DIAG_SYNC_ALL_OPS");
	D.sync_all_ops = sync_all && !strcmp(sync_all, "1");
	D.lastop_pending = D.lastop_unsynced = 0;
	D.lastop_write = D.last_flush - 1.0;
	D.part = 0;
	M.len = 0;   /* a new session's log starts at offset 0 */
	M.base = 0;
	memset(&D.st, 0, sizeof(D.st));
	D.open = 1;

	int ok = mkdirs(D.dir) == 0;
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	unsigned seq = ok ? next_sequence() : 0;
	unsigned rnd = (unsigned)(D.t0.tv_nsec ^ (D.t0.tv_sec << 7) ^ (uintptr_t)&tm) & 0xffff;
	snprintf(D.session_id, sizeof(D.session_id), "%06u-%04d%02d%02d-%02d%02d%02d-%05u", seq,
		 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, rnd);

	char p[512];
	if (ok) {
		/* previous session still marked active? */
		char marker[1024] = {0};
		join(p, sizeof(p), "active.session");
		if (read_file(p, marker, sizeof(marker), 0) > 0)
			write_crash_report(prev, marker);
		ok = open_session_file() == 0;
	}
	if (ok) {
		int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			char m[512];
			int n = snprintf(m, sizeof(m), "id=%s\napp=%s\nversion=%s\nbuild=%s\nhost=%s\n",
					 D.session_id, D.app, D.version, D.build, D.host);
			if (do_write(fd, m, (size_t)n) < 0)
				D.st.write_errors++;
			fsync(fd);
			close(fd);
		}
		join(p, sizeof(p), "lastop");
		D.lastop_fd = open(p, O_WRONLY | O_CREAT, 0644);
		prune();
	}
	char text[512];
	snprintf(text, sizeof(text), "%s %s build=%s host=%s session=%s", D.app, D.version, D.build,
		 D.host, D.session_id);
	emit_locked(NX2D_INFO, NX2C_DIAG, 1000, text);
	if (prev->unclean) {
		snprintf(text, sizeof(text), "previous session %s ended unexpectedly; last op: %s; report %s",
			 prev->session_id, prev->last_op[0] ? prev->last_op : "-",
			 prev->report_path[0] ? prev->report_path : "-");
		emit_locked(NX2D_WARN, NX2C_CRASH, 1001, text);
	}
	flush_locked(1);
	pthread_mutex_unlock(&D.lock);
	return ok ? 0 : -1;
}

void nx2diag_close(const char *reason)
{
	pthread_mutex_lock(&D.lock);
	if (!D.open) {
		pthread_mutex_unlock(&D.lock);
		return;
	}
	char text[256];
	snprintf(text, sizeof(text), "session end: %s (lines=%llu dropped=%llu write_errors=%llu)",
		 reason ? reason : "normal", (unsigned long long)D.st.lines_written,
		 (unsigned long long)D.st.lines_dropped, (unsigned long long)D.st.write_errors);
	emit_locked(NX2D_INFO, NX2C_DIAG, 1002, text);
	write_lastop_locked(1);
	flush_locked(1);
	if (D.fd >= 0)
		close(D.fd);
	if (D.lastop_fd >= 0)
		close(D.lastop_fd);
	D.fd = D.lastop_fd = -1;
	char p[512];
	join(p, sizeof(p), "active.session");
	unlink(p);
	D.open = 0;
	pthread_mutex_unlock(&D.lock);
}

int nx2diag_is_open(void) { return D.open; }
const char *nx2diag_session_id(void) { return D.session_id; }
const char *nx2diag_session_path(void) { return D.path; }

char *nx2diag_log_copy(uint64_t off, size_t max, size_t *len, uint64_t *total)
{
	char *out = NULL;
	size_t n = 0;
	pthread_mutex_lock(&D.lock);
	flush_locked(0);   /* lines still in the buffer belong to the log */
	uint64_t end = M.base + M.len;
	if (off < M.base)
		off = M.base;
	if (off < end) {
		n = (size_t)(end - off);
		if (n > max)
			n = max;
		out = malloc(n ? n : 1);
		if (out)
			memcpy(out, M.p + (size_t)(off - M.base), n);
		else
			n = 0;
	}
	if (total)
		*total = end;
	pthread_mutex_unlock(&D.lock);
	*len = n;
	return out;
}

void nx2diag_log(int level, int comp, int code, const char *fmt, ...)
{
	if (level < D.min_level) {
		__atomic_fetch_add(&D.st.lines_below_level, 1, __ATOMIC_RELAXED);
		return;
	}
	char text[LINE_MAX_LEN];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	if (comp == NX2C_CRASH || code == 4120 || code == 4121 || code == 3075) {
		char clean[NX2F_NOTE_BYTES];
		nx2flight_note(nx2diag_sanitize(text, clean, sizeof(clean)));
	}
	pthread_mutex_lock(&D.lock);
	emit_locked(level, comp, code, text);
	pthread_mutex_unlock(&D.lock);
}

void nx2diag_flush(int sync)
{
	pthread_mutex_lock(&D.lock);
	if (sync)
		write_lastop_locked(1);
	flush_locked(sync);
	pthread_mutex_unlock(&D.lock);
}

void nx2diag_op(int comp, int code, const char *fmt, ...)
{
	nx2flight(NX2F_OP, 0, (uint64_t)code);
	char text[384], clean[384];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	nx2diag_sanitize(text, clean, sizeof(clean));
	if (comp == NX2C_SHUTDOWN || (comp == NX2C_GFX && code >= 16340 && code <= 16369))
		nx2flight_note(clean);
	pthread_mutex_lock(&D.lock);
	int sync = D.sync_all_ops || comp == NX2C_BOOT || comp == NX2C_SHUTDOWN ||
		comp == NX2C_KERNEL || comp == NX2C_NET || comp == NX2C_BRIDGE ||
		comp == NX2C_GFX || comp == NX2C_SIM ||
		(comp == NX2C_CODE && code >= 4200 && code <= 4210);
	memset(D.lastop, ' ', sizeof(D.lastop));
	long long ms = D.open ? (long long)(nx2diag_uptime() * 1000.0 + 0.5) : 0;
	char sign = ms < 0 ? '-' : '+';
	if (ms < 0)
		ms = -ms;
	int n = snprintf(D.lastop, sizeof(D.lastop), "session=%s\n%c%lld.%03lld %s %d %s\n", D.session_id,
			 sign, ms / 1000, ms % 1000, nx2diag_comp_name(comp), code, clean);
	if (n > 0 && n < (int)sizeof(D.lastop))
		D.lastop[n] = ' ';
	D.lastop[sizeof(D.lastop) - 1] = '\n';
	D.lastop_pending = 1;
	D.st.ops_recorded++;
	/* also into the ring, so a crash report shows the sequence */
	char line[512];
	size_t pl = format_prefix(line, sizeof(line), NX2D_DEBUG, comp, code);
	snprintf(line + pl, sizeof(line) - pl, "op %s", clean);
	ring_put(line, strlen(line));
	if (sync || mono_now() - D.lastop_write >= 1.0)
		write_lastop_locked(sync);
	if ((D.ops_to_log || (comp == NX2C_GFX && code >= 16340 && code <= 16369)) && D.fd >= 0) {
		size_t n = strlen(line);
		if (D.buf_len + n + 1 > BUF_SIZE)
			flush_locked(0);
		memcpy(D.buf + D.buf_len, line, n);
		D.buf_len += n;
		D.buf[D.buf_len++] = '\n';
	}
	if (sync || (D.ops_to_log && flush_due()))
		flush_locked(sync);
	pthread_mutex_unlock(&D.lock);
}

static void emergency_line(char *clean)
{
	int fd = D.fd;
	if (fd >= 0) {
		size_t n = strlen(clean);
		clean[n] = '\n';
		(void)write(fd, clean, n + 1);
		fsync(fd);
	}
}

void nx2diag_emergency(const char *fmt, ...)
{
	char text[384], clean[384];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	nx2diag_sanitize(text, clean, sizeof(clean));
	nx2flight_note(clean);
	if (pthread_mutex_trylock(&D.lock)) {
		emergency_line(clean);
		return;
	}
	D.in_crash = 1;
	emit_locked(NX2D_ERROR, NX2C_SHUTDOWN, 30022, clean);
	D.in_crash = 0;
	pthread_mutex_unlock(&D.lock);
}

void nx2diag_crash(const char *reason, const char *detail)
{
	char text[LINE_MAX_LEN], clean[LINE_MAX_LEN];
	snprintf(text, sizeof(text), "CRASH %s: %s", reason ? reason : "?", detail ? detail : "");
	nx2diag_sanitize(text, clean, sizeof(clean));
	nx2flight_note(clean);
	/* May run while another thread holds the lock: try for a short while,
	 * then write only a self-contained line. Do not mutate another
	 * writer's buffer or ring when we interrupted it. */
	int locked = 0;
	for (int i = 0; i < 1000 && !locked; i++)
		locked = pthread_mutex_trylock(&D.lock) == 0;
	if (!locked) {
		emergency_line(clean);
		return;
	}
	D.in_crash = 1;
	write_lastop_locked(1);
	if (D.fd >= 0) {
		flush_locked(0);
		emit_locked(NX2D_FATAL, NX2C_CRASH, 9000, text);
		static const char hdr[] = "---- letzte Zeilen (Ring) ----\n";
		if (do_write(D.fd, hdr, sizeof(hdr) - 1) < 0)
			D.st.write_errors++;
		for (unsigned i = 0; i < RING_LINES; i++) {
			const char *l = D.ring[(D.ring_next + i) % RING_LINES];
			if (!l[0])
				continue;
			if (do_write(D.fd, l, strlen(l)) < 0 || do_write(D.fd, "\n", 1) < 0)
				D.st.write_errors++;
		}
		/* The next boot reads only the tail. A full ring can exceed it. */
		if (do_write(D.fd, clean, strlen(clean)) < 0 || do_write(D.fd, "\n", 1) < 0)
			D.st.write_errors++;
		fsync(D.fd);
	} else {
		fprintf(stderr, "%s\n", text);
	}
	D.in_crash = 0;
	pthread_mutex_unlock(&D.lock);
}

void nx2diag_get_stats(struct nx2diag_stats *st)
{
	pthread_mutex_lock(&D.lock);
	*st = D.st;
	st->lines_below_level = __atomic_load_n(&D.st.lines_below_level, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&D.lock);
}

size_t nx2diag_ring_snapshot(char *buf, size_t size)
{
	size_t o = 0;
	if (!size)
		return 0;
	pthread_mutex_lock(&D.lock);
	for (unsigned i = 0; i < RING_LINES; i++) {
		const char *l = D.ring[(D.ring_next + i) % RING_LINES];
		if (!l[0])
			continue;
		int n = snprintf(buf + o, size - o, "%s\n", l);
		if (n < 0 || (size_t)n >= size - o) {
			o = size - 1;
			break;
		}
		o += (size_t)n;
	}
	buf[o] = 0;
	pthread_mutex_unlock(&D.lock);
	return o;
}
