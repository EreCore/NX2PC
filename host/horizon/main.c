/* SPDX-License-Identifier: GPL-2.0-or-later
 * NX2PC startup, diagnostics, session management and shutdown.
 * Every step is logged to sdmc:/NX2Diagnostics/NX2PC/ before it runs
 * (a fault ends the game's process without a word), and shown on screen.
 * Plus opens "Exit NX2PC?"; closing stops the guest programs,
 * syncs and unmounts the disk and halts the kernel before returning to the
 * homebrew menu.
 */
#include <errno.h>
#include <setjmp.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <lkl.h>

#include "nx2host.h"
#include "nx2gpu.h"
#include "nx2hw.h"
#include "nx2diag.h"
#include "nx2prof.h"
#include "nx2kernel.h"
#include "nx2blk.h"
#include "rt.h"
#include "mm/va.h"
#include "terminal.h"
#include "resume.h"
#include "gfx.h"
#include "gfxmode.h"
#include "exit_policy.h"

void nx2h_report_limits(void);
void nx2h_log_heap(void);

static PadState pad;
static int lines_shown;
static int exit_requested;   /* appletMainLoop() said the system wants us gone */
static int console_ok;
static int main_interrupted;   /* the main thread came back by longjmp, out of any call */

/* Closing the game from the HOME menu. Without this lock the system ends
 * the process at once, in the middle of whatever it does: about 1700 code
 * images mapped through ldr:ro, a GPU session with work in flight, the disk
 * mounted. Session 47 ends like that, without a line of our shutdown, and
 * subsequent homebrew launches froze. With the lock appletMainLoop()
 * returns false and the system waits up to 15 s; our whole shutdown takes
 * about 1.5 s (session 48). horizon.c guards the 15 s. */
static int exit_locked;

static void resume_services(void)
{
	nx2h_audio_resume();
}

static void on_applet_event(AppletHookType hook, void *arg)
{
	(void)arg;
	if (hook == AppletHookType_OnExitRequest) {
		exit_requested = 1;
		nx2h_exit_asked();
	} else if (!exit_requested && (hook == AppletHookType_OnResume ||
		   (hook == AppletHookType_OnFocusState && appletGetFocusState() == AppletFocusState_InFocus))) {
		resume_services();
	}
}

/* The system's messages reach this program through the main loop. When that
 * hangs (Linux did in session 65), closing the game from the HOME menu would
 * go unnoticed and end the process the hard way again: a thread looks after
 * them as soon as the loop has not come by for two seconds. */
bool __real_appletMainLoop(void);
static volatile u64 loop_seen;
static Mutex loop_lock;
static volatile int loop_watch;

static bool messages(void)
{
	mutexLock(&loop_lock);
	bool go_on = __real_appletMainLoop();
	if (go_on && !exit_requested && !loop_watch)
		nx2h_audio_poll_route();
	mutexUnlock(&loop_lock);
	return go_on && !exit_requested;   /* also when the other one got the request */
}

bool __wrap_appletMainLoop(void)
{
	__atomic_store_n(&loop_seen, nx2h_monotonic_ns(), __ATOMIC_RELAXED);
	return messages();
}

static Thread loop_thread;
static void watch_loop(void *arg)
{
	(void)arg;
	while (loop_watch) {
		u64 before = nx2h_monotonic_ns();
		svcSleepThread(200000000LL);
		u64 now = nx2h_monotonic_ns();
		/* S83 showed long pauses without a corresponding resume hook. */
		if (loop_watch && !exit_requested && nx2_resume_gap(before, now)) {
			resume_services();
			NX2_LOGI(BOOT, 2401, "watch paused for %llu ms, refreshing services",
				 (unsigned long long)((now - before) / 1000000ULL));
		}
		if (loop_watch && !exit_requested)
			nx2h_audio_poll_route();
		u64 seen = __atomic_load_n(&loop_seen, __ATOMIC_RELAXED);
		if (seen && nx2h_monotonic_ns() - seen > 2000000000ULL && !exit_requested)
			messages();
	}
}

static void lock_exit(void)
{
	static AppletHookCookie cookie;
	appletHook(&cookie, on_applet_event, NULL);
	/* Horizon calls the subscription for AppletMessage_Resume "Restart". */
	Result notify = appletSetRestartMessageEnabled(true);
	NX2_LOGI(BOOT, 2402, "resume notifications rc=%#x", notify);
	Result rc = appletLockExit();
	exit_locked = R_SUCCEEDED(rc);
	nx2h_audio_poll_route();
	loop_watch = 1;
	if (R_FAILED(threadCreate(&loop_thread, watch_loop, NULL, NULL, 0x4000, 0x2B, -2))) {
		loop_watch = 0;
	} else if (R_FAILED(threadStart(&loop_thread))) {
		loop_watch = 0;
		threadClose(&loop_thread);
	}
	NX2_LOGI(BOOT, 2396, "appletLockExit rc=%#x, main loop watched %s", rc, loop_watch ? "yes" : "no");
}

/* libounce retires the GPU driver and closes the window's layer after main
 * has returned (_closeDrivers in its runtime/init.c, this is its last step;
 * linked with --wrap). Only then may the system end the process or return to
 * hbloader. Verify the heap here -- AFTER __nx_gpu_exit(), loop_thread close,
 * __real___nx_win_exit(), and _threadReleaseExited() -- and keep
 * __nx_applet_exit_mode = 1 unless teardown is verifiably clean. */
extern u32 __nx_applet_exit_mode;
void _threadReleaseExited(void);
static int pending_next_load;       /* 0 = none, 1 = hbmenu, 2 = restart self */
static int pending_emergency_dirty;
static int diag_deferred_close;
static const char *pending_diag_why = "Plus";

static void stop_loop_watch(void)
{
	if (loop_watch) {
		loop_watch = 0;
		threadWaitForExit(&loop_thread);
		threadClose(&loop_thread);
	}
}

static int path_is_file(const char *path)
{
	struct stat sb;
	return path && stat(path, &sb) == 0 && S_ISREG(sb.st_mode);
}

static int queue_menu_target(int mode)
{
	static const char menu[] = "sdmc:/hbmenu.nro";
	if (!envHasNextLoad()) {
		NX2_LOGW(SHUTDOWN, 30014, "next-load unavailable");
		return -1;
	}
	(void)mode;
	if (!path_is_file(menu)) {
		NX2_LOGW(SHUTDOWN, 30014, "hbmenu unavailable");
		return -1;
	}
	Result rc = envSetNextLoad(menu, menu);
	NX2_OP(SHUTDOWN, 30013, "envSetNextLoad hbmenu rc=%#x", rc);
	return R_SUCCEEDED(rc) ? 0 : -1;
}

void __real___nx_win_exit(void);
void __wrap___nx_win_exit(void)
{
	stop_loop_watch();
	__real___nx_win_exit();
	_threadReleaseExited();

	int odd = nx2h_audit_heap("post-drivers", 1);
	int handoff_ok = nx2_clean_loader_handoff(exit_requested, odd, pending_emergency_dirty);
	if (handoff_ok && pending_next_load && queue_menu_target(pending_next_load) == 0) {
		__nx_applet_exit_mode = 0;
		NX2_OP(SHUTDOWN, 30018, "post-driver heap clean (odd=0): loader handoff armed");
	} else {
		__nx_applet_exit_mode = 1;
		if (envHasNextLoad())
			envSetNextLoad("", "");
		NX2_LOGW(SHUTDOWN, 30019,
			 "loader handoff suppressed (exit=%d odd=%d dirty=%d req=%d): forcing clean process exit",
			 exit_requested, odd, pending_emergency_dirty, pending_next_load);
	}
	if (diag_deferred_close) {
		diag_deferred_close = 0;
		nx2diag_close(pending_diag_why);
	}
	if (!exit_locked)
		return;
	exit_locked = 0;
	nx2h_exit_done();
	appletUnlockExit();
	for (int i = 0; exit_requested && i < 50; i++)
		svcSleepThread(100000000LL);
}

static void say(const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	NX2_LOGI(BOOT, 2100, "%s", b);
	if (console_ok) {
		printf("%s\n", b);
		consoleUpdate(NULL);
	}
	lines_shown++;
}

static int plus_dialog(void)
{
	if (!console_ok)
		return 1;
	printf("\n\x1b[7m Exit NX2PC? \x1b[0m   A: Exit   B: Cancel\n");
	consoleUpdate(NULL);
	for (;;) {
		if (!appletMainLoop()) {
			exit_requested = 1;   /* HOME → close: shut down in order */
			return 1;
		}
		padUpdate(&pad);
		u64 d = padGetButtonsDown(&pad);
		if (d & HidNpadButton_A)
			return 1;
		if (d & HidNpadButton_B) {
			say("continue");
			return 0;
		}
		svcSleepThread(16000000);
	}
}

/* runs a guest program, its output to screen and log */
static int out_pipe[2];
static int run_guest(const char *path, char *const argv[])
{
	char *envp[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "TERM=dumb", "LANG=en_US.UTF-8", NULL };
	uint64_t t0 = nx2h_monotonic_ns();
	long pid = nx2_spawn(path, argv, envp);
	if (pid < 0) {
		say("  %s: launch failed (%ld)", path, pid);
		return -1;
	}
	int wst = 0;
	char buf[1024];
	uint64_t killed_at = 0;
	for (int killed = 0;;) {
		if (nx2h_fatal_requested())
			return -1;
		if (!killed && !appletMainLoop()) {
			/* the system asks to exit: stop the program, then shut down */
			lkl_sys_kill((int)pid, 9);
			exit_requested = killed = 1;
			killed_at = nx2h_monotonic_ns();
		}
		if (killed && nx2h_monotonic_ns() - killed_at > 5000000000ULL) {
			NX2_LOGW(BOOT, 2102, "%s: still running after SIGKILL, stopping at kernel shutdown", path);
			return -1;
		}
		long n = lkl_sys_read(out_pipe[0], buf, sizeof(buf) - 1);
		if (n > 0) {
			buf[n] = 0;
			if (console_ok) {
				printf("%s", buf);
				consoleUpdate(NULL);
			}
			NX2_LOGI(BOOT, 2101, "Output: %s", buf);
			continue;
		}
		nx2_reap_orphans();
		long w = nx2_wait_child(pid, &wst, 1 /* WNOHANG */);
		if (w == pid)
			break;
		nx2_reap_threads();
		svcSleepThread(20000000);
	}
	int status = (wst & 0x7f) ? 128 + (wst & 0x7f) : (wst >> 8) & 0xff;
	say("  -> %s exited with %d after %.0f ms", path, status, (nx2h_monotonic_ns() - t0) / 1e6);
	return status;
}

/* The guest's network (auto-started at boot & terminal menu): virtio-net + NAT
 * of the host's sockets, the guest's resolver, the clock by SNTP. */
static void clock_status(const char *source)
{
	nx2prof_set_driver("RTC/source", source);
	int fd = (int)lkl_sys_open("/run/nx2linux/clock-source", LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	if (fd >= 0) {
		lkl_sys_write(fd, source, strlen(source));
		lkl_sys_write(fd, "\n", 1);
		lkl_sys_close(fd);
	}
}

static void synced_clock(void)
{
	nx2h_clock_save((uint64_t)(nx2k_wall_ns() / 1000000000LL));
	clock_status("SNTP");
}

static void net_on(char *msg, size_t size)
{
	if (nx2k_net_up()) {
		struct nx2_net_status ns;
		if (nx2h_net_ctl(NX2_NET_OP_STATUS, &ns) == 0 && ns.ssid[0])
			snprintf(msg, size, "Network on (10.0.2.15 · Wi-Fi: %s, %u/3)", ns.ssid, ns.wifi_bars);
		else
			snprintf(msg, size, "Network already on (10.0.2.15)");
		return;
	}
	int nr = nx2k_net_start();
	if (nr) {
		snprintf(msg, size, "Network unavailable (%s)", nx2h_strerror(nr));
		return;
	}
	nx2k_net_guest_config();
	int64_t off = 0;
	if (!nx2k_time_sync("pool.ntp.org", &off) || !nx2k_time_sync("162.159.200.1", &off)) {
		synced_clock();
		snprintf(msg, size, "Network on (10.0.2.15), clock set (offset %.0f s)", off / 1e9);
	} else
		snprintf(msg, size, "Network on (10.0.2.15), clock not synchronized");
}

static void wifi_select(char *msg, size_t size)
{
	long rc = nx2h_net_ctl(NX2_NET_OP_APPLET, NULL);
	struct nx2_net_status ns;
	memset(&ns, 0, sizeof(ns));
	nx2h_net_ctl(NX2_NET_OP_STATUS, &ns);
	if (ns.conn_status == 4 && ns.ssid[0])
		snprintf(msg, size, "Wi-Fi connected: %s (%u/3) · guest network %s", ns.ssid, ns.wifi_bars,
			 ns.guest_net_up ? "active" : "off");
	else if (rc == 0)
		snprintf(msg, size, "Wi-Fi status updated (guest network %s)", ns.guest_net_up ? "active" : "off");
	else
		snprintf(msg, size, "Wi-Fi selector unavailable (%ld). Use System Settings.", rc);
}

static volatile int sntp_stop_flag;

static void boot_sntp_thread(void *arg)
{
	(void)arg;
	static const char *const servers[] = {
		"162.159.200.1",  /* Cloudflare NTP (works even if DNS is still waking up) */
		"216.239.35.0",   /* Google NTP */
	};
	static const unsigned delays[] = { 0, 3, 7, 15, 30, 60 };
	for (unsigned attempt = 0; attempt < sizeof(delays) / sizeof(*delays); attempt++) {
		if (__atomic_load_n(&sntp_stop_flag, __ATOMIC_ACQUIRE) || nx2h_fatal_requested())
			return;
		if (attempt) {
			/* Allow Horizon's non-blocking nifm Wi-Fi request time to associate */
			for (unsigned i = 0; i < 10 * delays[attempt]; i++) {
				if (__atomic_load_n(&sntp_stop_flag, __ATOMIC_ACQUIRE) || nx2h_fatal_requested())
					return;
				svcSleepThread(100000000LL);
			}
			nx2h_net_keepalive_poll();
			struct nx2_net_status ns = { 0 };
			nx2h_net_ctl(NX2_NET_OP_STATUS, &ns);
			nx2k_net_refresh_dns();
			char detail[96];
			snprintf(detail, sizeof(detail), "type=%u conn=%u bars=%u/3 nifm_rc=%#x ip=%s",
				 ns.conn_type, ns.conn_status, ns.wifi_bars, ns.nifm_rc, ns.ip_addr ? "yes" : "no");
			nx2prof_set_driver("WLAN/Net", detail);
		}
		int64_t off = 0;
		for (unsigned s = 0; s < sizeof(servers) / sizeof(servers[0]); s++) {
			if (__atomic_load_n(&sntp_stop_flag, __ATOMIC_ACQUIRE) || nx2h_fatal_requested())
				return;
			if (nx2k_time_sync(servers[s], &off) == 0) {
				synced_clock();
				NX2_LOGI(TIME, 15005, "boot background SNTP synced via %s (offset %.1f s)",
					 servers[s], off / 1e9);
				return;
			}
		}
	}
	NX2_LOGI(TIME, 15006, "boot background SNTP offline (using Horizon hardware RTC)");
}

static void sync_guest_timezone(void)
{
	char tz[64] = "";
	if (nx2h_timezone_name(tz, sizeof(tz)) != 0 || !tz[0])
		return;
	lkl_sys_mkdir("/run/nx2linux", 0755);
	int fd = (int)lkl_sys_open("/run/nx2linux/timezone", LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	if (fd >= 0) {
		char line[72];
		int n = snprintf(line, sizeof(line), "%s\n", tz);
		if (n > 0)
			lkl_sys_write(fd, line, (size_t)n);
		lkl_sys_close(fd);
	}
	char zpath[128];
	snprintf(zpath, sizeof(zpath), "/usr/share/zoneinfo/%s", tz);
	int zfd = (int)lkl_sys_open(zpath, LKL_O_RDONLY, 0);
	if (zfd >= 0) {
		lkl_sys_close(zfd);
		lkl_sys_unlink("/etc/localtime");
		if (lkl_sys_symlink(zpath, "/etc/localtime") == 0)
			NX2_LOGI(TIME, 15011, "guest timezone synced -> %s", tz);
	}
}

static nx2h_thread_t sntp_bg_thread;
static int sntp_bg_started;
static void join_sntp(void)
{
	if (sntp_bg_started) {
		__atomic_store_n(&sntp_stop_flag, 1, __ATOMIC_RELEASE);
		nx2h_thread_join(sntp_bg_thread);
		sntp_bg_started = 0;
	}
}


/* code mapped through RO and run: the one thing the sandbox cannot prove */
static int test_ro_image(void)
{
	const struct nx2h_info *in = nx2h_info();
	void *st = nx2h_stage_alloc(2 * 4096);
	if (!st)
		return -1;
	memset(st, 0, 2 * 4096);
	uint32_t *code = st;
	code[0] = 0x52800540;   /* mov w0, #42 */
	code[1] = 0xd65f03c0;   /* ret */
	uint64_t dst = nx2_va_alloc(NX2_VA_IMAGE, 2 * 4096, 65536, 0);
	if (!dst) {
		nx2h_stage_free(st, 2 * 4096);
		say("  RO image: no free address range");
		return -1;
	}
	struct nx2h_range r[] = { { 0, 4096, NX2H_PROT_R | NX2H_PROT_X }, { 4096, 4096, NX2H_PROT_R | NX2H_PROT_W } };
	NX2_OP(CODE, 4200, "selftest MapJitImage dst=%#llx stage=%p", (unsigned long long)dst, st);
	int rc = nx2h_image_map(dst, st, 2 * 4096, r, 2);
	if (rc) {
		nx2h_stage_free(st, 2 * 4096);
		nx2_va_free(NX2_VA_IMAGE, dst, 2 * 4096);
		say("  RO MapJitImage: error %s", nx2h_strerror(rc));
		return -1;
	}
	NX2_OP(CODE, 4201, "selftest call mapped code");
	int v = ((int (*)(void))dst)();
	NX2_OP(CODE, 4202, "selftest write RW page of the image (code returned %d)", v);
	*(volatile uint32_t *)(dst + 4096) = 7;   /* the RW page */
	NX2_OP(CODE, 4203, "selftest UnmapJitCode");
	rc = nx2h_image_unmap(dst, st, 2 * 4096);
	if (!rc) {
		nx2h_stage_free(st, 2 * 4096);
		nx2_va_free(NX2_VA_IMAGE, dst, 2 * 4096);
	}
	(void)in;
	say("  RO image: ran code, got %d (expected 42), release %s", v, rc ? "error" : "ok");
	return v == 42 && !rc ? 0 : -1;
}

/* Last steps of main-side exit: apply any staged NRO update, close console/
 * platform state, and arm fail-safe process exit until __wrap___nx_win_exit()
 * verifies the loader heap after __nx_gpu_exit and __nx_win_exit. */
static void finish(const char *why)
{
	__nx_applet_exit_mode = 1;
	pending_emergency_dirty = 0;
	pending_diag_why = why ? why : "Plus";
	pending_next_load = exit_requested ? 0 : 1;
	/* Stop the watch thread and console framebuffer before the pre-driver audit. */
	stop_loop_watch();
	if (console_ok)
		consoleExit(NULL);
	console_ok = 0;
	NX2_OP(SHUTDOWN, 30010, "release platform");
	int odd = nx2h_fini();
	if (odd)
		NX2_LOGW(SHUTDOWN, 30011,
			 "Heap before driver shutdown: %d blocks not free/RW (recheck after GPU/window shutdown)", odd);
	else
		NX2_LOGI(SHUTDOWN, 30012, "Heap before driver shutdown: all free and RW");
	diag_deferred_close = 1;
	nx2diag_flush(1);
}

/* Bring-up stages: each is written to the card (synced) before and after
 * it runs, so the last line on the card names the step a crash happened in.
 * sdmc:/switch/NX2PC/stufe.txt with a number stops after that stage. */
static int max_stage = 99;
static int stage(int n, const char *what)
{
	NX2_OP(BOOT, 2300 + n, "Stage %d: %s", n, what);
	if (n > max_stage) {
		NX2_LOGW(BOOT, 2399, "stopped before stage %d (stufe.txt)", n);
		return 0;
	}
	return 1;
}
static void stage_done(int n) { NX2_OP(BOOT, 2350 + n, "Stage %d complete", n); }

int main(int argc, char **argv)
{
	/* Stage 0: diagnostics first, before anything that touches the GPU,
	 * the heap layout or host loader. fsdev is mounted by libounce's __appInit. */
	u64 host_pid = 0;
	char host_title[20] = "?";
	if (R_SUCCEEDED(svcGetInfo(&host_pid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)))
		snprintf(host_title, sizeof(host_title), "%016llx", (unsigned long long)host_pid);
	struct nx2diag_options o = { .directory = nx2h_diag_dir(), .app = "NX2PC", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = host_title, .ops_to_log = 1 };
	struct nx2diag_previous prev;
	nx2diag_open(&o, &prev);
	nx2h_heap_baseline();
	nx2prof_init(NX2_BUILD_ID, host_title, "boot");
	nx2prof_mark("main_start", 0, NX2_BUILD_ID);
	NX2_OP(BOOT, 2300, "Stage 0: entered main, diagnostics open");
	jmp_buf fatal_jb;
	if (setjmp(fatal_jb) != 0) {
		main_interrupted = 1;
		goto emergency_shutdown;
	}
	nx2h_arm_main_recovery(&fatal_jb);
	lock_exit();
	NX2_LOGI(BOOT, 2397, "started as %s", argc > 0 && argv[0] ? argv[0] : "?");
	FILE *sf = fopen("sdmc:/switch/NX2PC/stufe.txt", "r");
	if (sf) {
		if (fscanf(sf, "%d", &max_stage) != 1)
			max_stage = 99;
		fclose(sf);
		NX2_LOGW(BOOT, 2398, "stufe.txt: stop at stage %d", max_stage);
	}
	if (stage(1, "consoleInit")) {
		consoleInit(NULL);
		console_ok = 1;
		stage_done(1);
	}
	if (stage(2, "input")) {
		padConfigureInput(8, HidNpadStyleSet_NpadStandard);
		padInitializeAny(&pad);
		stage_done(2);
	}
	if (console_ok) {
		printf("\x1b[1mNX2PC %s\x1b[0m  (Development Build, self-test)\n\n", NX2_BUILD_ID);
		consoleUpdate(NULL);
	}
	if (prev.unclean)
		say("Previous session ended unexpectedly: %s", prev.last_op[0] ? prev.last_op : "?");

	/* guests reading CNTFRQ_EL0 get the counter CNTPCT_EL0 really runs at */
	extern uint64_t nx2_rewrite_cntfrq;
	nx2_rewrite_cntfrq = armGetSystemTickFreq();
	int hrc = NX2H_EINVAL;
	if (stage(3, "Platform (memory regions, ldr:ro)")) {
		hrc = nx2h_init();
		stage_done(3);
	}
	const struct nx2h_info *hi = nx2h_info();
	nx2prof_mark("platform_init", -1, hi->profile);
	say("Host title %s (profile %s), memory %llu MiB, kernel budget %llu KiB", hi->host_title, hi->profile,
	    (unsigned long long)(hi->mem_total >> 20), (unsigned long long)(hi->sysres_total >> 10));
	if (stage(4, "Resource limits and heap")) {
		nx2h_report_limits();
		nx2h_log_heap();
		nx2h_report("start");
		int tst = nx2h_thread_selftest();
		say("Thread ID: %s", tst > 0 ? "ok" : tst == 0 ? "ERROR (create != self)" : "no thread");
		if (tst <= 0) {
			NX2_LOGE(BOOT, 2391, "thread id self-test failed (%d): the kernel would stop at once", tst);
			hrc = hrc ? hrc : NX2H_EINVAL;
		}
		stage_done(4);
	}
	if (hrc) {
		say("Platform unavailable (%s). Apps require ldr:ro from hbloader.", nx2h_strerror(hrc));
		goto wait_exit;
	}
	say("Data window %#llx-%#llx, code window %#llx-%#llx, data %s", (unsigned long long)hi->data_lo,
	    (unsigned long long)hi->data_hi, (unsigned long long)hi->image_lo, (unsigned long long)hi->image_hi,
	    hi->data_anywhere ? "from heap" : "per svcMapPhysicalMemory");
	nx2_va_init(hi->data_lo, hi->data_hi, hi->image_lo, hi->image_hi);

	if (!stage(5, "Map and execute RO image"))
		goto wait_exit;
	say("1/5 RO image mapping");
	if (test_ro_image())
		goto wait_exit;
	stage_done(5);
	if (!stage(6, "Open root disk"))
		goto wait_exit;
	say("2/5 Root disk");
	char disk[256];
	snprintf(disk, sizeof(disk), "%s/disk/root", nx2h_app_dir());
	struct nx2_blk *b = nx2_blk_open(disk, 0);
	if (!b) {
		say("  Linux disk: %s", nx2_blk_problem());
		say("  Copy the whole folder switch/NX2PC/disk to the card again.");
		goto wait_exit;
	}
	int id = nx2_blk_add(b);
	stage_done(6);
	if (id < 0 || !stage(7, "Start kernel")) {
		nx2_blk_close(b);
		goto wait_exit;
	}
	say("3/5 Kernel");
	nx2h_runtime(1);
	(void)nx2h_gpu_init();
	/* NX2PC (+1 GiB RAM budget allowed on MKW with 8.8 GiB free):
	 * 512 MiB LKL RAM on >=6 GiB hosts doubles ext4/page/dentry cache so hot
	 * KDE/Konsole/SystemSettings files stay resident in RAM without SD reads. */
	uint64_t mem = !strcmp(hi->profile, "civ7") ? (128ULL << 20)
		     : (hi->mem_avail_at_start >= (6144ULL << 20)) ? (512ULL << 20)
		     : (256ULL << 20);
	uint64_t t0 = nx2h_monotonic_ns();
	if (nx2k_start(mem, NULL)) {
		say("  Kernel failed to start");
		goto wait_exit;
	}
	char mnt[64];
	long r = nx2k_mount_root(mnt, sizeof(mnt));
	if (r < 0) {
		say("  ext4 mount failed (%ld)", r);
		goto stop_kernel;
	}
	lkl_sys_chroot(mnt);
	lkl_sys_chdir("/");
	lkl_sys_mount("proc", "/proc", "proc", 0, NULL);
	lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
	lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	lkl_sys_mkdir("/dev/pts", 0755);
	lkl_sys_mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=0666");
	nx2k_dev_setup();
	lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	lkl_sys_mount("tmpfs", "/run", "tmpfs", 0, NULL);
	sync_guest_timezone();
	clock_status(nx2h_clock_source());
	int64_t k_ms = (int64_t)((nx2h_monotonic_ns() - t0) / 1000000ULL);
	say("  Kernel + Disk in %lld ms", (long long)k_ms);
	{
		char kd[96];
		struct nx2_blk_stats bs = { 0 };
		nx2_blk_global_stats(&bs);
		snprintf(kd, sizeof(kd), "lkl=%lluMiB blk_cache=%lluMiB",
			 (unsigned long long)(mem >> 20), (unsigned long long)(bs.cache_size >> 20));
		nx2prof_mark("kernel_mount", k_ms, kd);
		nx2prof_set_driver("Memory", kd);
	}
	stage_done(7);
	/* Always submit a non-blocking Horizon nifm Wi-Fi request and bring up
	 * virtio-net + NAT unconditionally at boot (even if conn_status == 0 at
	 * T=0s or under 90DNS/DNS-MITM), so Wi-Fi/downloads work immediately and
	 * never stay dead due to an early boot offline check. */
	{
		uint64_t tn0 = nx2h_monotonic_ns();
		nx2h_net_keepalive_start();
		struct nx2_net_status ns;
		memset(&ns, 0, sizeof(ns));
		nx2h_net_ctl(NX2_NET_OP_STATUS, &ns);
		if (nx2k_net_start() == 0) {
			nx2k_net_guest_config();
			char nd[128];
			snprintf(nd, sizeof(nd), "virtio-net/NAT up (conn=%u ssid=%.48s bars=%u/3)",
				 ns.conn_status, ns.ssid[0] ? ns.ssid : "-", ns.wifi_bars);
			nx2prof_mark("net_start", (int64_t)((nx2h_monotonic_ns() - tn0) / 1000000ULL), nd);
			nx2prof_set_driver("WLAN/Net", nd);
			NX2_LOGI(NET, 14041,
				 "auto-started guest network unconditionally (conn=%u Wi-Fi=%s bars=%u/3 wireless=%u)",
				 ns.conn_status, ns.ssid[0] ? ns.ssid : "-", ns.wifi_bars, ns.wireless_on);
			__atomic_store_n(&sntp_stop_flag, 0, __ATOMIC_RELEASE);
			if (nx2h_thread_create(&sntp_bg_thread, boot_sntp_thread, NULL, NULL, 64 * 1024, -1) == 0)
				sntp_bg_started = 1;
		} else {
			nx2prof_set_driver("WLAN/Net", "unavailable at boot");
			NX2_LOGW(NET, 14042, "boot auto-net unavailable (conn_status=%u wireless=%u)",
				 ns.conn_status, ns.wireless_on);
		}
		struct nx2_bt_status bt = { 0 };
		if (!nx2h_bt_ctl(NX2_BT_OP_STATUS, &bt))
			nx2prof_set_driver("Bluetooth", bt.note);
		struct nx2_gpu_info gi;
		nx2h_gpu_info(&gi);
		/* EGL can only start after the terminal drops its CPU framebuffer. */
		nx2prof_set_driver("GPU-Bridge", gi.flags & NX2_GPU_FLAG_OUNCEVK ? "OunceVK registered, EGL inactive" : "software");
		char tz[64] = "UTC";
		nx2h_timezone_name(tz, sizeof(tz));
		nx2prof_set_driver("RTC/Timezone", tz);
	}
	nx2h_report("kernel up");
	{
		struct { uint64_t h, f, m; } dfl = { 0, 0, 0 };
		long sa[6] = { 17, (long)&dfl, 0, 8, 0, 0 };
		lkl_syscall(134, sa);
	}
	for (int i = 0; i < 3; i++)
		lkl_sys_open("/dev/null", LKL_O_RDWR, 0);
	lkl_sys_pipe2(out_pipe, LKL_O_CLOEXEC | LKL_O_NONBLOCK);
	lkl_sys_dup3(out_pipe[1], 1, 0);
	lkl_sys_dup3(out_pipe[1], 2, 0);
	lkl_sys_close(out_pipe[1]);
	nx2k_disk_grow_start();

	if (!stage(8, "Arch Linux ARM programs"))
		goto stop_kernel_wait;
	say("4/5 Arch Linux ARM programs");
	char *a1[] = { "uname", "-a", NULL };
	run_guest("/usr/bin/uname", a1);
	if (exit_requested)
		goto stop_kernel_wait;
	char *a2[] = { "bash", "-c", "id; echo \"6*7=$((6*7))\"; ls /usr | wc -l; pacman --version | head -2", NULL };
	run_guest("/usr/bin/bash", a2);
	nx2h_report("programs");
	stage_done(8);
	say("5/5 done");

	/* Stage 9: the interactive terminal (login bash on a pty). The network
	 * is switched on from its menu: the terminal comes first, whatever the
	 * sockets do (0.2.4 ended without a line after socketInitializeDefault). */
	if (!exit_requested && stage(9, "Terminal")) {
		static const struct nx2_term_host th = { net_on, wifi_select, NULL, NULL, NULL };
		if (console_ok)
			consoleExit(NULL);
		console_ok = 0;
		int tr = nx2_terminal_run(&pad, &th, &exit_requested);
		if (nx2h_fatal_requested())
			goto emergency_shutdown;
		if (tr >= 0)
			goto shutdown;
		consoleInit(NULL);
		console_ok = 1;
		stage_done(9);
		say("Terminal unavailable (see log)");
	}
	say("Plus: Exit NX2PC");
stop_kernel_wait:
	for (;;) {
		if (nx2h_fatal_requested())
			goto emergency_shutdown;
		if (exit_requested || !appletMainLoop()) {
			exit_requested = 1;
			break;
		}
		padUpdate(&pad);
		u64 down = padGetButtonsDown(&pad);
		if ((down & HidNpadButton_Plus) && plus_dialog())
			break;
		svcSleepThread(16000000);
	}
shutdown:
	join_sntp();
	nx2k_disk_grow_stop();
	NX2_OP(SHUTDOWN, 30006, "join guest and M:N workers");
	if (nx2_guest_drain(nx2h_exit_left(5000))) {
		nx2h_request_fatal_shutdown("guest drain incomplete");
		goto emergency_shutdown;
	}
	nx2_gfxmode_pending(1);
	nx2_sigtramp_close();
	say("Exiting: syncing file system");
	NX2_OP(SHUTDOWN, 30001, "sync");
	lkl_sys_sync();
	lkl_sys_umount("/run", 0);
	lkl_sys_umount("/tmp", 0);
	lkl_sys_umount("/dev/pts", 0);
	lkl_sys_umount("/dev", 0);
	lkl_sys_umount("/sys", 0);
	lkl_sys_umount("/proc", 0);
	/* the root read-only: ext4 writes its journal out and marks itself
	 * clean, so the next mount needs no recovery */
	NX2_OP(SHUTDOWN, 30002, "remount / read-only");
	long ro = lkl_sys_mount(NULL, "/", NULL, 32 | 1 /* MS_REMOUNT | MS_RDONLY */, NULL);
	if (ro)
		NX2_LOGW(SHUTDOWN, 30003, "remount / read-only: %ld (journal replayed at the next start)", ro);
	nx2_blk_report(b);
	nx2_prof_collect_now();
	nx2prof_write_file(nx2h_diag_dir(), nx2diag_session_id(), NULL);
stop_kernel:
	join_sntp();
	say("Stopping kernel");
	NX2_OP(SHUTDOWN, 30007, "close audio, USB and network request");
	nx2h_hw_fini();
	nx2_image_cache_clear();
	nx2k_stop();   /* stops the network device (NAT) first */
	nx2_blk_close(b);
	NX2_OP(SHUTDOWN, 30008, "close GPU bridge");
	nx2h_gpu_fini();
	nx2h_runtime(0);
	if (nx2h_net_ready())
		socketExit();
	nx2h_disarm_main_recovery();
	nx2h_report("end");
	finish(exit_requested ? "HOME" : "Plus");
	return 0;

emergency_shutdown:
	nx2h_disarm_main_recovery();
	/* A panicked kernel or an interrupted worker may own locks. Do not
	 * re-enter LKL, mutate its heap or close services underneath it. */
	nx2diag_crash("emergency shutdown", nx2h_fatal_reason());
	__atomic_store_n(&sntp_stop_flag, 1, __ATOMIC_RELEASE);
	int screen_free = 0, workers = nx2h_quiesce_threads(exit_requested ? 1200 : 3000);
	if (!workers && !main_interrupted && !exit_requested) {
		/* No thread of ours is left in guest code, the kernel or the
		 * driver: give everything back in the order of a normal end. Should
		 * the driver hang over a lock of a thread that is gone, closing the
		 * game from the HOME menu still works (watch_loop, exit_guard). */
		nx2diag_emergency("every thread has left, giving the rest back");
		stop_loop_watch();
		nx2_terminal_emergency_close();
		nx2h_hw_fini();
		nx2h_gpu_fini();
		if (nx2h_net_ready())
			socketExit();
		if (console_ok)
			consoleExit(NULL);
		console_ok = 0;
		if (!nx2h_emergency_release()) {
			(void)nx2h_fini();
			nx2h_runtime(0);
		} else {
			(void)nx2h_fini();
		}
		screen_free = 1;
	}
	/* hbloader unloads this NRO on return: only from a clean process after
	 * __nx_gpu_exit / __nx_win_exit. Defer envSetNextLoad until then. */
	if (nx2h_emergency_handoff() && !exit_requested) {
		__nx_applet_exit_mode = 1;
		pending_next_load = 1;
		pending_emergency_dirty = 0;
		pending_diag_why = "emergency";
		diag_deferred_close = 1;
		nx2diag_flush(1);
		return 0;
	}
	if (!exit_requested) {
		/* A frozen picture without a word looks like a dead console. Never
		 * open a second GSV session over a live EGL display: the message
		 * goes onto the screen that is there. */
		if (screen_free) {
			consoleInit(NULL);
			console_ok = 1;
		} else if (!console_ok && nx2_terminal_emergency_screen(nx2h_fatal_reason(), main_interrupted)) {
			nx2diag_emergency("no screen for the message");
		}
		if (console_ok) {
			printf("\n\x1b[1mNX2PC stopped after a fatal error.\x1b[0m\n%s\n\n"
			       "Press HOME and close the game.\n", nx2h_fatal_reason());
			consoleUpdate(NULL);
		}
		nx2diag_emergency("unsafe loader handoff prevented, waiting for HOME");
		while (!exit_requested && appletMainLoop())
			svcSleepThread(50000000LL);
	}
	nx2h_exit_force("closed after a fatal error");

wait_exit:
	nx2h_gpu_fini();
	say("Plus: Exit NX2PC");
	for (;;) {
		if (nx2h_fatal_requested())
			goto emergency_shutdown;
		if (!appletMainLoop()) {
			exit_requested = 1;
			break;
		}
		padUpdate(&pad);
		if ((padGetButtonsDown(&pad) & HidNpadButton_Plus) && plus_dialog())
			break;
		svcSleepThread(16000000);
	}
	nx2h_disarm_main_recovery();
	finish(exit_requested ? "HOME" : "selftest stopped");
	return 0;
}
