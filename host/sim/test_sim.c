/* SPDX-License-Identifier: GPL-2.0-or-later
 * Tests of the sandbox host (host/sim): Horizon rules, resource model,
 * fault injection. Runs on the laptop natively and as aarch64 under qemu;
 * the code-execution test only runs where the host is aarch64.
 *
 *   test_sim <scratch dir>                 functional tests (profile stress)
 *   test_sim <scratch dir> capacity        capacity of the civ7/mkw model (report)
 */
#include "nx2host.h"
#include "nx2diag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); \
	fputc('\n', stderr); } } while (0)

static void open_diag(const char *dir, const char *name)
{
	char d[512];
	snprintf(d, sizeof(d), "%s/%s", dir, name);
	struct nx2diag_options o = { .directory = d, .app = "NX2PC", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = nx2h_info()->host_title };
	nx2diag_open(&o, NULL);
}

static void test_wx_rules(void)
{
	uint64_t a = 0;
	CHECK(nx2h_data_map(&a, 64 * 1024) == 0 && a, "data map");
	memset((void *)a, 0x5a, 64 * 1024);
	CHECK(nx2h_data_protect(a, 4096, NX2H_PROT_R | NX2H_PROT_X) == NX2H_EINVAL, "data became executable");
	CHECK(nx2h_data_protect(a, 4096, NX2H_PROT_R) == 0, "data R");
	CHECK(nx2h_data_unmap(a, 64 * 1024) == 0, "data unmap");

	void *st = nx2h_stage_alloc(3 * 4096);
	CHECK(st != NULL, "stage");
	uint64_t dst;
	CHECK(nx2h_image_find(3 * 4096, &dst) == 0, "find");
	struct nx2h_range rwx[] = { { 0, 4096, NX2H_PROT_R | NX2H_PROT_W | NX2H_PROT_X } };
	CHECK(nx2h_image_map(dst, st, 3 * 4096, rwx, 1) == NX2H_EINVAL, "RWX image accepted");
	struct nx2h_range overlap[] = { { 0, 8192, NX2H_PROT_R | NX2H_PROT_X }, { 4096, 4096, NX2H_PROT_R } };
	CHECK(nx2h_image_map(dst, st, 3 * 4096, overlap, 2) == NX2H_EINVAL, "overlapping ranges accepted");

	/* A real function: mov w0, #42; ret (aarch64). */
	uint32_t *code = st;
	code[0] = 0x52800540;
	code[1] = 0xd65f03c0;
	memcpy((char *)st + 4096, "data", 5);
	struct nx2h_range ok[] = { { 0, 4096, NX2H_PROT_R | NX2H_PROT_X }, { 4096, 4096, NX2H_PROT_R | NX2H_PROT_W } };
	CHECK(nx2h_image_map(dst, st, 3 * 4096, ok, 2) == 0, "image map");
#if defined(__aarch64__)
	int (*fn)(void) = (int (*)(void))dst;
	CHECK(fn() == 42, "mapped code did not run");
	/* WriteCode: patch to mov w0, #7 */
	uint32_t patch = 0x528000e0;
	CHECK(nx2h_image_write(dst, &patch, 4) == 0, "image write");
	CHECK(fn() == 7, "patched code did not run");
#endif
	CHECK(!strcmp((char *)dst + 4096, "data"), "image data");
	strcpy((char *)dst + 4096, "changed");
	CHECK(nx2h_image_unmap(dst, st, 3 * 4096) == 0, "image unmap");
	CHECK(!strcmp((char *)st + 4096, "changed"), "staging did not get the image's contents back");
	nx2h_stage_free(st, 3 * 4096);
}

static void test_image_order(void)
{
	uint64_t first = nx2h_info()->image_lo + 65536, addr;
	struct nx2h_range range = {0, 4096, NX2H_PROT_R};
	void *pages[4];
	for (int i = 3; i >= 0; i--) {
		pages[i] = nx2h_stage_alloc(4096);
		CHECK(pages[i] && !nx2h_image_map(first + i * 65536, pages[i], 4096, &range, 1), "reverse map");
	}
	CHECK(!nx2h_image_find(4096, &addr) && addr == first + 4 * 65536, "first fit");
	CHECK(!nx2h_image_unmap(first + 65536, pages[1], 4096), "unmap interior");
	CHECK(!nx2h_image_find(4096, &addr) && addr == first + 65536, "reuse hole");
	CHECK(nx2h_image_map(first, pages[1], 4096, &range, 1) == NX2H_EINVAL, "overwrite");
	CHECK(nx2h_image_find(UINT64_MAX, &addr) == NX2H_ENOSPACE, "overflow");
	for (int i = 0; i < 4; i++) {
		if (i != 1)
			CHECK(!nx2h_image_unmap(first + i * 65536, pages[i], 4096), "release image");
		nx2h_stage_free(pages[i], 4096);
	}
}

static volatile uint32_t word;
static void sleeper(void *arg)
{
	while (__atomic_load_n(&word, __ATOMIC_ACQUIRE) == 0)
		nx2h_wait_on_address(&word, 0, -1);
	*(int *)arg = 1;
}

static void test_threads_and_wait(void)
{
	int done = 0;
	nx2h_thread_t t;
	CHECK(nx2h_thread_create(&t, sleeper, &done, NULL, 256 * 1024, -1) == 0, "thread");
	nx2h_sleep_ns(20 * 1000000ULL);
	CHECK(!done, "woke too early");
	__atomic_store_n(&word, 1, __ATOMIC_RELEASE);
	nx2h_wake_address(&word, 1);
	CHECK(nx2h_thread_join(t) == 0 && done, "join/wake");
	CHECK(nx2h_wait_on_address(&word, 1, 1000000) == NX2H_ETIMEDOUT, "timeout");
}

static void idle(void *arg)
{
	volatile uint32_t *stop = arg;
	while (!*stop)
		nx2h_wait_on_address(stop, 0, -1);
}

static int thread_limit_probe(void)
{
	static volatile uint32_t stop;
	nx2h_thread_t ts[2048];
	int n = 0, rc = 0;
	stop = 0;
	while (n < 2048 && (rc = nx2h_thread_create(&ts[n], idle, (void *)&stop, NULL, 64 * 1024, -1)) == 0)
		n++;
	stop = 1;
	nx2h_wake_address(&stop, 1 << 30);
	for (int i = 0; i < n; i++)
		nx2h_thread_join(ts[i]);
	return rc == NX2H_ELIMIT ? n : -n;
}

/* Fault injection: images fail from the 4th on. */
static void test_injection(void)
{
	void *st = nx2h_stage_alloc(4096);
	int okc = 0, rc = 0;
	uint64_t dsts[8];
	for (int i = 0; i < 6; i++) {
		struct nx2h_range r[] = { { 0, 4096, NX2H_PROT_R } };
		if (nx2h_image_find(4096, &dsts[i]))
			break;
		rc = nx2h_image_map(dsts[i], st, 4096, r, 1);
		if (rc)
			break;
		okc++;
		nx2h_image_unmap(dsts[i], st, 4096);
	}
	CHECK(okc == 3 && rc == NX2H_EMAPS, "injection: %d ok, rc %d", okc, rc);
	nx2h_stage_free(st, 4096);
}

/* Isolate the per-live-image correction from unchanged page-table and
 * block costs. The archived 1761 KiB includes the rest of the workload. */
static void calibration(void)
{
	enum { N = 201, LEN = 8192 };
	struct nx2h_range r[] = { {0, 4096, NX2H_PROT_R}, {4096, 4096, NX2H_PROT_W | NX2H_PROT_R} };
	const struct nx2h_info *info = nx2h_info();
	struct nx2h_stats st;
	void *pages[N];
	int n = 0;
	for (; n < N; n++) {
		pages[n] = nx2h_stage_alloc(LEN);
		if (!pages[n])
			break;
		if (nx2h_image_map(info->image_lo + ((uint64_t)n << 21), pages[n], LEN, r, 2)) {
			nx2h_stage_free(pages[n], LEN);
			break;
		}
	}
	nx2h_stats(&st);
	CHECK(n == N && st.image_maps == N, "expected %d live images, got %d", N, n);
	uint64_t old = 330 * 1024 + (N + 1) * 4096 + N * 6 * 64;
	uint64_t estimate = 1761 * 1024 + st.sysres_used - old;
	CHECK(estimate / 1024 == 1896, "Konsole: %.2f KiB", estimate / 1024.0);
	while (n > 0) {
		n--;
		CHECK(!nx2h_image_unmap(info->image_lo + ((uint64_t)n << 21), pages[n], LEN), "unmap %d", n);
		nx2h_stage_free(pages[n], LEN);
	}
	nx2h_stats(&st);
	CHECK(!st.image_maps && !st.mem_used && st.sysres_used == 330 * 1024, "incomplete refund");
}

static void limits(void)
{
	const struct nx2h_info *info = nx2h_info();
	struct nx2h_stats st;
	nx2h_stats(&st);
	CHECK(info->cores == 6 && info->max_image_maps == 4096, "core or mapping limit");
	if (!strcmp(info->profile, "mkw")) {
		CHECK(info->thread_limit == 128 && info->mem_total == (9024ULL << 20) &&
		      st.mem_free == (4122ULL << 20) && info->sysres_total == 65536 * 1024 &&
		      st.sysres_used == 3772 * 1024, "mkw limits");
	} else {
		CHECK(!strcmp(info->profile, "civ7") && info->thread_limit == 64 &&
		      info->mem_total == (6869ULL << 20) && st.mem_free == (2646ULL << 20) &&
		      info->sysres_total == 2048 * 1024 && st.sysres_used == 330 * 1024, "civ7 limits");
		calibration();
	}
}

static void stress(void)
{
	const struct nx2h_info *info = nx2h_info();
	CHECK(!strcmp(info->profile, "stress") && info->mem_avail_at_start == (2ULL << 20), "stress budget");
	uint64_t a = 0;
	CHECK(nx2h_data_map(&a, 3ULL << 20) == NX2H_ENOMEM, "over budget");
	CHECK(nx2h_data_map(&a, 4096) == NX2H_ERESOURCE, "sysres injection");
	nx2h_thread_t t;
	volatile uint32_t stop = 1;
	CHECK(nx2h_thread_create(&t, idle, (void *)&stop, NULL, 65536, -1) == NX2H_ELIMIT, "thread injection");
	void *p = nx2h_stage_alloc(4096);
	struct nx2h_range r = {0, 4096, NX2H_PROT_R};
	CHECK(p && nx2h_image_map(info->image_lo, p, 4096, &r, 1) == NX2H_EMAPS, "image injection");
	if (p)
		nx2h_stage_free(p, 4096);
	struct nx2h_stats st;
	nx2h_stats(&st);
	CHECK(!st.mem_used && !st.image_maps && !st.threads && st.failures_enomem == 1 &&
	      st.failures_eresource == 1 && st.failures_elimit == 1, "failed charges");
}

static void crash_at_second_map(const char *scratch)
{
	uint64_t a = nx2h_info()->image_lo;
	void *p = nx2h_stage_alloc(4096);
	struct nx2h_range r = {0, 4096, NX2H_PROT_R};
	CHECK(p && !nx2h_image_map(a, p, 4096, &r, 1) && !nx2h_image_unmap(a, p, 4096), "first map");
	pid_t child = fork();
	if (child == 0) {
		open_diag(scratch, "crash");
		nx2h_image_map(a, p, 4096, &r, 1);
		_exit(2);
	}
	int status;
	CHECK(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
	      WEXITSTATUS(status) == 128 + SIGSEGV, "injected crash did not terminate child");
	if (p)
		nx2h_stage_free(p, 4096);
}

/* One capacity phase per process (fresh model each time). */
static void cap_images(int packed)
{
	const struct nx2h_info *in = nx2h_info();
	struct nx2h_stats st;
	int images = 0, rc = 0;
	uint64_t bytes = 0, next = in->image_lo;
	for (;;) {
		void *s = nx2h_stage_alloc(256 * 1024);
		if (!s) {
			rc = NX2H_ENOMEM;
			break;
		}
		/* packed: back to back (64 KiB aligned) as the NX2PC loader puts
		 * them; scattered: one per 2 MiB slot, as an ASLR-style loader would */
		uint64_t dst = packed ? next : in->image_lo + (uint64_t)images * (2ULL << 20);
		next = dst + 256 * 1024;
		struct nx2h_range r[] = { { 0, 192 * 1024, NX2H_PROT_R | NX2H_PROT_X },
					  { 192 * 1024, 64 * 1024, NX2H_PROT_R | NX2H_PROT_W } };
		if (dst + 256 * 1024 > in->image_hi || (rc = nx2h_image_map(dst, s, 256 * 1024, r, 2))) {
			if (!rc)
				rc = NX2H_ENOSPACE;
			nx2h_stage_free(s, 256 * 1024);
			break;
		}
		images++;
		bytes += 256 * 1024;
	}
	nx2h_stats(&st);
	printf("KAPAZITAET profil=%s abbilder_256KiB_%s=%d (%llu MiB) ende=\"%s\" sysres=%llu/%llu KiB\n",
	       in->profile, packed ? "gepackt" : "verstreut", images, (unsigned long long)(bytes >> 20),
	       nx2h_strerror(rc), (unsigned long long)(st.sysres_used >> 10),
	       (unsigned long long)(in->sysres_total >> 10));
	NX2_LOGI(SIM, 1200, "capacity images %s: %d (%llu MiB), end: %s", packed ? "packed" : "scattered",
		 images, (unsigned long long)(bytes >> 20), nx2h_strerror(rc));
}

static void cap_data(int large)
{
	const struct nx2h_info *in = nx2h_info();
	struct nx2h_stats st;
	int n = 0, rc = 0;
	uint64_t sz = large ? (2ULL << 20) : (1ULL << 20);
	for (;;) {
		/* small: 1 MiB at 4 KiB-aligned addresses 3 MiB apart (no sharing of
		 * tables); large: 2 MiB aligned 2 MiB pieces (block entries) */
		uint64_t a = large ? in->data_lo + (uint64_t)n * sz : in->data_lo + 4096 + (uint64_t)n * (3ULL << 20);
		if ((rc = nx2h_data_map(&a, sz)))
			break;
		n++;
	}
	nx2h_stats(&st);
	printf("KAPAZITAET profil=%s daten_%s=%d (%llu MiB) ende=\"%s\" sysres=%llu KiB\n", in->profile,
	       large ? "2MiB_ausgerichtet" : "1MiB_4KiB_verstreut", n, (unsigned long long)((n * sz) >> 20),
	       nx2h_strerror(rc), (unsigned long long)(st.sysres_used >> 10));
}

static void cap_threads(void)
{
	int threads = thread_limit_probe();
	printf("CAPACITY profile=%s threads=%d (limit %d is an estimate pending hardware measurement)\n",
	       nx2h_info()->profile, threads, nx2h_info()->thread_limit);
}

static void capacity(const char *scratch)
{
	void (*phases[])(void) = { NULL };
	(void)phases;
	for (int ph = 0; ph < 5; ph++) {
		pid_t p = fork();
		if (p == 0) {
			if (nx2h_init())
				_exit(1);
			open_diag(scratch, nx2h_info()->profile);
			switch (ph) {
			case 0: cap_images(0); break;
			case 1: cap_images(1); break;
			case 2: cap_data(0); break;
			case 3: cap_data(1); break;
			case 4: cap_threads(); break;
			}
			nx2h_report("capacity phase");
			nx2diag_close("capacity");
			fflush(stdout);
			_exit(0);
		}
		int status;
		waitpid(p, &status, 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "capacity phase %d: %d", ph, status);
	}
}

static void test_fault_is_fatal(const char *scratch)
{
	pid_t p = fork();
	if (p == 0) {
		open_diag(scratch, "fault");
		NX2_OP(SIM, 1300, "about to touch an unmapped page");
		*(volatile int *)(nx2h_info()->data_hi - 4096) = 1;   /* reserved, not mapped */
		_exit(0);
	}
	int status = 0;
	waitpid(p, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + 11, "fault did not end the process: %d", status);
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	if (argc == 3 && !strcmp(argv[2], "capacity")) {
		capacity(argv[1]);
		return failures != 0;
	}
	if (argc == 3 && !strcmp(argv[2], "inject")) {
		setenv("NX2SIM_FAULTS", "image:after=3", 1);
		setenv("NX2SIM_PROFILE", "stress", 1);
		if (nx2h_init())
			return 1;
		open_diag(argv[1], "inject");
		test_injection();
		nx2diag_close(NULL);
		printf("%s: %d checks, %d failures\n", failures ? "ERROR" : "OK", checks, failures);
		return failures != 0;
	}
	setenv("NX2SIM_PROFILE", "stress", 0);
	if (nx2h_init())
		return 1;
	if (argc == 3 && !strcmp(argv[2], "crash")) {
		crash_at_second_map(argv[1]);
		return failures != 0;
	}
	if (argc == 3) {
		open_diag(argv[1], argv[2]);
		if (!strcmp(argv[2], "stress"))
			stress();
		else if (!strcmp(argv[2], "limits"))
			limits();
		else
			return 2;
		nx2diag_close(NULL);
		printf("%d checks, %d failures\n", checks, failures);
		return failures != 0;
	}
	open_diag(argv[1], "functional");
	test_wx_rules();
	test_image_order();
	test_threads_and_wait();
	int n = thread_limit_probe();
	CHECK(n == nx2h_info()->thread_limit, "thread limit: %d of %d", n, nx2h_info()->thread_limit);
	test_fault_is_fatal(argv[1]);
	nx2h_report("functional");
	nx2diag_close(NULL);
	printf("%s: %d checks, %d failures\n", failures ? "ERROR" : "OK", checks, failures);
	return failures != 0;
}
