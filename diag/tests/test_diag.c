/* SPDX-License-Identifier: GPL-2.0-or-later
 * Tests for NX2Diagnostics. Runs natively and under qemu-aarch64.
 * Usage: test_diag <empty scratch directory>
 * The "crash" test re-executes itself with "child-crash" to leave a session
 * without nx2diag_close(), exactly as a fault on the console would.
 */
#include "nx2diag.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stdint.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); \
	fputc('\n', stderr); } } while (0)

static char base[512];

static void subdir(char *out, size_t n, const char *name)
{
	snprintf(out, n, "%s/%s", base, name);
}

static long file_size(const char *p)
{
	struct stat sb;
	return stat(p, &sb) == 0 ? (long)sb.st_size : -1;
}

static int count_files(const char *dir, const char *prefix, long *total)
{
	DIR *d = opendir(dir);
	int n = 0;
	if (total)
		*total = 0;
	if (!d)
		return -1;
	struct dirent *de;
	while ((de = readdir(d)))
		if (!strncmp(de->d_name, prefix, strlen(prefix))) {
			n++;
			if (total) {
				char p[1024];
				snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
				*total += file_size(p);
			}
		}
	closedir(d);
	return n;
}

static char *slurp(const char *p)
{
	FILE *f = fopen(p, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *b = malloc((size_t)n + 1);
	size_t got = fread(b, 1, (size_t)n, f);
	b[got] = 0;
	fclose(f);
	return b;
}

static struct nx2diag_options opts(const char *dir)
{
	struct nx2diag_options o = {0};
	o.directory = dir;
	o.app = "NX2PC";
	o.version = "0.1.0";
	o.build_id = "0.1.0+test";
	o.host_title = "sim:test";
	return o;
}

static void test_sanitize(void)
{
	char out[512];
	struct { const char *in, *must_not, *must; } cases[] = {
		{ "login password=hunter2 ok", "hunter2", "password=***" },
		{ "Authorization: Bearer abc.def.ghi", "abc.def", "Authorization:***" },
		{ "GET https://example.org/search?q=private+stuff&x=1 200", "private", "https://example.org/search?…" },
		{ "{\"access_token\":\"ya29.A0ARrdaM\"}", "ya29", "***" },
		{ "open /home/nx2/Documents/Resume.pdf failed", "Resume", "/home/nx2/<…>" },
		{ "config /home/nx2/.config/kwinrc ok", "<…>", "/home/nx2/.config/kwinrc" },
		{ "key 3f8a9c2b1d4e5f60718293a4b5c6d7e8f9a0b1c2 used", "3f8a9c2b1d4e5f60718293a4b5c6d7e8f9a0b1c2", "<blob:40>" },
		{ "ctl\x01\x1b[31mred", "\x1b", "ctl??[31mred" },
		{ "cookie: SID=abcdef; path=/", "abcdef", "cookie:***" },
		{ "bypass=3 monkey=4", "***", "bypass=3 monkey=4" },
		{ "/usr/lib/libQt6Core.so.6 loaded", "<", "/usr/lib/libQt6Core.so.6" },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		nx2diag_sanitize(cases[i].in, out, sizeof(out));
		CHECK(!strstr(out, cases[i].must_not), "sanitize[%zu] leaked '%s': %s", i, cases[i].must_not, out);
		CHECK(strstr(out, cases[i].must) != NULL, "sanitize[%zu] missing '%s': %s", i, cases[i].must, out);
	}
	/* truncation never overflows */
	char small[8];
	nx2diag_sanitize("0123456789abcdef", small, sizeof(small));
	CHECK(strlen(small) == 7, "truncate: %s", small);
}

static void test_clean_session(void)
{
	char dir[600];
	subdir(dir, sizeof(dir), "clean");
	struct nx2diag_options o = opts(dir);
	struct nx2diag_previous prev;
	CHECK(nx2diag_open(&o, &prev) == 0, "open");
	CHECK(!prev.unclean, "fresh dir reported unclean");
	NX2_LOGI(BOOT, 2000, "boot phase %d", 1);
	NX2_LOGD(BOOT, 2001, "below level");
	char marker[700];
	snprintf(marker, sizeof(marker), "%s/active.session", dir);
	CHECK(file_size(marker) > 0, "active.session missing during session");
	char path[600];
	snprintf(path, sizeof(path), "%s", nx2diag_session_path());
	nx2diag_close("test");
	CHECK(file_size(marker) < 0, "active.session left after close");
	char *log = slurp(path);
	CHECK(log && strstr(log, " I boot 2000 boot phase 1"), "line format: %s", log ? log : "(none)");
	CHECK(log && !strstr(log, "below level"), "debug line written");
	CHECK(log && strstr(log, "session end: test"), "end line");
	free(log);
	/* second open: previous was clean */
	CHECK(nx2diag_open(&o, &prev) == 0, "reopen");
	CHECK(!prev.unclean, "clean previous reported unclean");
	nx2diag_close(NULL);
}

/* LOG over the bridge reads the session from memory (on Horizon the live
 * file cannot be opened twice): same bytes as the file, offsets across parts. */
static void test_log_copy(void)
{
	char dir[600];
	subdir(dir, sizeof(dir), "copy");
	struct nx2diag_options o = opts(dir);
	o.file_cap = 4096;   /* several parts */
	CHECK(nx2diag_open(&o, NULL) == 0, "open");
	for (int i = 0; i < 200; i++)
		NX2_LOGI(BOOT, 2000, "copy line %d", i);
	size_t n = 0, n2 = 0;
	uint64_t total = 0, total2 = 0;
	char *all = nx2diag_log_copy(0, 1u << 20, &n, &total);
	CHECK(all && n == total && n > 2 * 4096, "copy of %zu of %llu bytes", n, (unsigned long long)total);
	CHECK(all && strstr(all, "copy line 0") && strstr(all, "copy line 199"), "first or last line missing");
	char *tail = nx2diag_log_copy(total - 100, 1u << 20, &n2, &total2);
	CHECK(tail && n2 == 100 && total2 == total && !memcmp(tail, all + total - 100, 100), "tail copy");
	free(tail);
	tail = nx2diag_log_copy(total, 1u << 20, &n2, &total2);
	CHECK(!tail && n2 == 0, "nothing new at the end");
	tail = nx2diag_log_copy(10, 50, &n2, &total2);
	CHECK(tail && n2 == 50 && !memcmp(tail, all + 10, 50), "bounded copy");
	free(tail);
	/* the part files together hold the same bytes */
	size_t got = 0;
	for (int part = 0; part < 100 && all; part++) {
		char p[700];
		if (part)
			snprintf(p, sizeof(p), "%s/session-%s.%d.log", dir, nx2diag_session_id(), part);
		else
			snprintf(p, sizeof(p), "%s/session-%s.log", dir, nx2diag_session_id());
		char *f = slurp(p);
		if (!f)
			break;
		size_t fl = strlen(f);
		CHECK(got + fl <= n && !memcmp(f, all + got, fl), "part %d differs from the copy", part);
		got += fl;
		free(f);
	}
	CHECK(got == n, "parts hold %zu of %zu bytes", got, n);
	free(all);
	nx2diag_close(NULL);
	/* a new session starts at offset 0 */
	CHECK(nx2diag_open(&o, NULL) == 0, "reopen");
	all = nx2diag_log_copy(0, 1u << 20, &n, &total);
	CHECK(all && strstr(all, "NX2PC") && !strstr(all, "copy line"), "old session in the new copy");
	free(all);
	nx2diag_close(NULL);
}

static void test_critical_is_synced(void)
{
	char dir[600];
	subdir(dir, sizeof(dir), "sync");
	struct nx2diag_options o = opts(dir);
	o.flush_interval_ms = 60000;   /* only criticality may flush */
	CHECK(nx2diag_open(&o, NULL) == 0, "open");
	NX2_LOGI(GFX, 15000, "buffered info");
	char *log = slurp(nx2diag_session_path());
	CHECK(log && !strstr(log, "buffered info"), "info flushed before interval");
	free(log);
	NX2_LOGE(MEM, 3005, "map failed rc=0xce01");
	log = slurp(nx2diag_session_path());
	CHECK(log && strstr(log, "buffered info") && strstr(log, "rc=0xce01"), "error not on disk at once");
	free(log);
	nx2diag_close(NULL);
}

static void child_crash(const char *dir)
{
	struct nx2diag_options o = opts(dir);
	nx2diag_open(&o, NULL);
	NX2_LOGI(ELF, 6001, "loading guest");
	NX2_OP(CODE, 4100, "MapJitImage dst=0x%x size=%u", 0x7100000, 65536u);
	NX2_LOGW(CODE, 4101, "about to die");
	_exit(3);   /* no nx2diag_close: like a fault on the console */
}

static void test_unclean_detection(const char *self)
{
	char dir[600];
	subdir(dir, sizeof(dir), "crash");
	pid_t pid = fork();
	if (pid == 0)
		child_crash(dir);   /* fork without exec: also works under qemu-user without binfmt */
	int status = 0;
	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 3, "child status %d", status);

	struct nx2diag_options o = opts(dir);
	struct nx2diag_previous prev;
	CHECK(nx2diag_open(&o, &prev) == 0, "open after crash");
	CHECK(prev.unclean, "unclean session not detected");
	CHECK(strstr(prev.last_op, "MapJitImage dst=0x7100000") != NULL, "last op: '%s'", prev.last_op);
	char *rep = prev.report_path[0] ? slurp(prev.report_path) : NULL;
	CHECK(rep && strstr(rep, "about to die") && strstr(rep, "MapJitImage"), "report content");
	free(rep);
	char *log = slurp(nx2diag_session_path());
	CHECK(log && strstr(log, "W crash 1001 previous session"), "unclean line in new log");
	free(log);
	nx2diag_close(NULL);
}

static void test_rotation_and_cap(void)
{
	char dir[600];
	subdir(dir, sizeof(dir), "rotate");
	struct nx2diag_options o = opts(dir);
	o.file_cap = 16 * 1024;
	o.dir_cap = 96 * 1024;
	for (int s = 0; s < 4; s++) {
		CHECK(nx2diag_open(&o, NULL) == 0, "open %d", s);
		for (int i = 0; i < 2000; i++)
			NX2_LOGI(SYS, 7000, "line %d of session %d with some padding text", i, s);
		nx2diag_close(NULL);
	}
	long total = 0;
	int n = count_files(dir, "session-", &total);
	CHECK(n > 1, "no continuation files (%d)", n);
	/* cap is enforced at rotation/open; the current file may exceed it by one part */
	CHECK((uint64_t)total <= o.dir_cap + o.file_cap + 64 * 1024, "dir cap exceeded: %ld", total);
}

/* In a full folder the oldest logs go, not the report just written. */
static void test_report_kept(void)
{
	char dir[600];
	subdir(dir, sizeof(dir), "full");
	struct nx2diag_options o = opts(dir);
	o.file_cap = 16 * 1024;
	o.dir_cap = 96 * 1024;
	for (int s = 0; s < 3; s++) {
		CHECK(nx2diag_open(&o, NULL) == 0, "open %d", s);
		for (int i = 0; i < 2000; i++)
			NX2_LOGI(SYS, 7000, "line %d of session %d with some padding text", i, s);
		nx2diag_close(NULL);
	}
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0)
		child_crash(dir);
	int status = 0;
	waitpid(pid, &status, 0);
	struct nx2diag_previous prev;
	CHECK(nx2diag_open(&o, &prev) == 0 && prev.unclean, "open after crash");
	for (int i = 0; i < 300; i++)
		NX2_LOGI(SYS, 7000, "line %d of the session after it with some padding text", i);
	char *rep = prev.report_path[0] ? slurp(prev.report_path) : NULL;
	CHECK(rep && strstr(rep, "about to die"), "the report was deleted (%s)", prev.report_path);
	free(rep);
	long total = 0;
	count_files(dir, "session-000001", &total);
	CHECK(!total, "the oldest log is still there (%ld bytes)", total);
	nx2diag_close(NULL);
}

static void *writer(void *arg)
{
	int id = (int)(long)arg;
	for (int i = 0; i < 5000; i++)
		NX2_LOGI(THREAD, 5000, "t%d i%d", id, i);
	return NULL;
}

static void test_threads(void)
{
	char dir[600];
	subdir(dir, sizeof(dir), "threads");
	struct nx2diag_options o = opts(dir);
	o.file_cap = 64u << 20;
	CHECK(nx2diag_open(&o, NULL) == 0, "open");
	pthread_t t[8];
	for (long i = 0; i < 8; i++)
		pthread_create(&t[i], NULL, writer, (void *)i);
	for (int i = 0; i < 8; i++)
		pthread_join(t[i], NULL);
	char path[600];
	snprintf(path, sizeof(path), "%s", nx2diag_session_path());
	nx2diag_close(NULL);
	char *log = slurp(path);
	int lines = 0, bad = 0;
	for (char *l = log; l && *l;) {
		char *e = strchr(l, '\n');
		if (!e)
			break;
		*e = 0;
		if (strstr(l, " thread 5000 ")) {
			lines++;
			int a, b;
			char *t5 = strstr(l, " thread 5000 t");
			if (!t5 || sscanf(t5, " thread 5000 t%d i%d", &a, &b) != 2 || a < 0 || a > 7)
				bad++;
		}
		l = e + 1;
	}
	CHECK(lines == 40000 && bad == 0, "threads: %d lines, %d torn", lines, bad);
	free(log);
}

static void test_write_failures(void)
{
	char dir[600];
	subdir(dir, sizeof(dir), "fail");
	struct nx2diag_options o = opts(dir);
	CHECK(nx2diag_open(&o, NULL) == 0, "open");
	nx2diag_inject_write_failures(3, ENOSPC);
	NX2_LOGE(BLK, 8000, "write while card full");
	NX2_LOGE(BLK, 8001, "second");
	NX2_LOGE(BLK, 8002, "third");
	NX2_LOGE(BLK, 8003, "after failures");
	struct nx2diag_stats st;
	nx2diag_get_stats(&st);
	CHECK(st.write_errors >= 3, "write errors not counted: %llu", (unsigned long long)st.write_errors);
	char ring[16384];
	nx2diag_ring_snapshot(ring, sizeof(ring));
	CHECK(strstr(ring, "write while card full") != NULL, "ring lost line");
	char *log = slurp(nx2diag_session_path());
	CHECK(log && strstr(log, "after failures"), "logging did not recover");
	free(log);
	nx2diag_close(NULL);
}

static void test_crash_path(void)
{
	char dir[600];
	subdir(dir, sizeof(dir), "crashpath");
	struct nx2diag_options o = opts(dir);
	CHECK(nx2diag_open(&o, NULL) == 0, "open");
	NX2_LOGI(PROC, 9100, "spawn kwin_wayland pid=%d", 12);
	nx2diag_crash("guest fault", "pc=0x7f00001234 in kwin_wayland");
	char *log = slurp(nx2diag_session_path());
	CHECK(log && strstr(log, "F crash 9000 CRASH guest fault") && strstr(log, "letzte Zeilen") &&
	      strstr(log, "spawn kwin_wayland"), "crash path output");
	free(log);
	nx2diag_close(NULL);
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "child-crash")) {
		child_crash(argv[2]);
		return 1;
	}
	if (argc != 2) {
		fprintf(stderr, "usage: %s <scratch dir>\n", argv[0]);
		return 2;
	}
	snprintf(base, sizeof(base), "%s", argv[1]);
	mkdir(base, 0755);
	test_sanitize();
	test_clean_session();
	test_log_copy();
	test_critical_is_synced();
	test_unclean_detection(argv[0]);
	test_rotation_and_cap();
	test_report_kept();
	test_threads();
	test_write_failures();
	test_crash_path();
	printf("%s: %d checks, %d failures\n", failures ? "ERROR" : "OK", checks, failures);
	return failures ? 1 : 0;
}
