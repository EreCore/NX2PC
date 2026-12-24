/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2term - sandbox test of the interactive terminal: boots the kernel from
 * the root disk as NX2PC.nro does, starts a login bash on a pty
 * (term/session.c) and drives it like a user through the terminal emulator
 * (term/vt.c): typing, Tab completion, history, pipes, scripts, ^C/^Z, job
 * control, colours, UTF-8, full-screen programs, exit and history saved.
 *
 *   NX2SIM_SD=<sd root> NX2SIM_PROFILE=civ7 qemu-aarch64 nx2term [shot.ppm]
 * Exit 0 only if every check holds.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <lkl.h>

#include "rt.h"
#include "mm/va.h"
#include "nx2diag.h"
#include "nx2kernel.h"
#include "nx2blk.h"
#include "tests/metrics.h"
#include "font.h"
#include "render.h"
#include "session.h"
#include "vt.h"

#define COLS 106
#define ROWS 32

static struct nx2vt vt;
static struct nx2_session ses;
static int failures, checks;

static void reply(void *ctx, const char *d, size_t n) { nx2_session_write(&ses, d, n); }

static void pump_ms(int ms)
{
	char buf[4096];
	uint64_t end = nx2h_monotonic_ns() + (uint64_t)ms * 1000000ULL;
	do {
		long n;
		while ((n = nx2_session_read(&ses, buf, sizeof(buf))) > 0) {
			static FILE *raw;
			if (!raw && getenv("NX2TERM_RAW"))
				raw = fopen(getenv("NX2TERM_RAW"), "wb");
			if (raw) {
				fwrite(buf, 1, (size_t)n, raw);
				fflush(raw);
			}
			nx2vt_write(&vt, buf, (size_t)n);
		}
		nx2_reap_threads();
		nx2h_sleep_ns(10000000);
	} while (nx2h_monotonic_ns() < end);
}

static int screen_has(const char *s)
{
	char line[COLS * 4 + 1];
	for (int y = 0; y < ROWS; y++) {
		nx2vt_row_text(&vt, y, line, sizeof(line));
		if (strstr(line, s))
			return 1;
	}
	return 0;
}

static int line_is(const char *s)
{
	char line[COLS * 4 + 1];
	for (int y = 0; y < ROWS; y++) {
		nx2vt_row_text(&vt, y, line, sizeof(line));
		if (!strcmp(line, s))
			return 1;
	}
	return 0;
}

static void dump(void)
{
	char line[COLS * 4 + 1];
	fprintf(stderr, "---- screen (cursor %d,%d alt %d) ----\n", vt.c.x, vt.c.y, vt.alt_active);
	for (int y = 0; y < ROWS; y++) {
		nx2vt_row_text(&vt, y, line, sizeof(line));
		fprintf(stderr, "|%s\n", line);
	}
}

/* waits up to ms for the screen to contain s */
static int wait_for(const char *s, int ms)
{
	for (int t = 0; t < ms; t += 100) {
		if (screen_has(s))
			return 1;
		pump_ms(100);
	}
	return screen_has(s);
}

static void check(const char *name, int ok)
{
	checks++;
	printf("%s %s\n", ok ? "OK    " : "ERROR", name);
	fflush(stdout);
	if (!ok) {
		failures++;
		dump();
	}
}

static void type(const char *s)
{
	nx2_session_write(&ses, s, strlen(s));
	pump_ms(50);
}

/* runs a command line and waits for a marker it prints */
static int run(const char *cmd, const char *expect, int ms)
{
	type(cmd);
	type("\r");
	return wait_for(expect, ms);
}

static void prompt_wait(void) { wait_for("]#", 30000); }

static void write_ppm(const char *path)
{
	static uint32_t px[1280 * 720];
	struct nx2_canvas c = { px, 1280, 1280, 720 };
	nx2_fill_rect(&c, 0, 0, 1280, 720, NX2_BG);
	nx2_render_vt(&c, &nx2_font_12x22, &vt, (1280 - COLS * 12) / 2, (720 - ROWS * 22) / 2, 1);
	FILE *f = fopen(path, "wb");
	if (!f)
		return;
	fprintf(f, "P6\n1280 720\n255\n");
	for (int i = 0; i < 1280 * 720; i++) {
		unsigned char rgb[3] = { (unsigned char)(px[i] & 255), (unsigned char)(px[i] >> 8 & 255),
					 (unsigned char)(px[i] >> 16 & 255) };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
}

static void must(long r, const char *what)
{
	if (r < 0 && r != -17) {
		fprintf(stderr, "nx2term: %s: %ld\n", what, r);
		exit(1);
	}
}

static int start_shell(void)
{
	nx2vt_reset(&vt);
	if (nx2_session_start(&ses, COLS, ROWS, "/usr/bin/bash"))
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	if (nx2h_init())
		return 1;
	const struct nx2h_info *hi = nx2h_info();
	struct nx2diag_options o = { .directory = nx2h_diag_dir(), .app = "NX2PC", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = hi->host_title,
				     .echo_stderr = getenv("NX2_ECHO") != NULL, .min_level = 0 };
	nx2diag_open(&o, NULL);
	nx2_va_init(hi->data_lo, hi->data_hi, hi->image_lo, hi->image_hi);
	char disk[512];
	snprintf(disk, sizeof(disk), "%s/disk/root", nx2h_app_dir());
	struct nx2_blk *b = nx2_blk_open(disk, 0);
	if (!b)
		return 1;
	must(nx2_blk_add(b), "disk add");
	uint64_t kmem = !strcmp(hi->profile, "civ7") ? (128ULL << 20) : (256ULL << 20);
	must(nx2k_start(kmem, NULL), "kernel start");
	char mnt[64];
	must(nx2k_mount_root(mnt, sizeof(mnt)), "mount root");
	must(lkl_sys_chroot(mnt), "chroot");
	must(lkl_sys_chdir("/"), "chdir");
	must(lkl_sys_mount("proc", "/proc", "proc", 0, NULL), "mount /proc");
	must(lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL), "mount /sys");
	must(lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL), "mount /dev");
	lkl_sys_mkdir("/dev/pts", 0755);
	must(lkl_sys_mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=0666"), "mount /dev/pts");
	nx2k_dev_setup();
	must(lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL), "mount /tmp");
	must(lkl_sys_mount("tmpfs", "/run", "tmpfs", 0, NULL), "mount /run");
	for (int i = 0; i < 3; i++)
		must(lkl_sys_open("/dev/null", LKL_O_RDWR, 0), "open /dev/null");
	/* the host task waits for its children itself (LKL lets it ignore SIGCHLD) */
	struct { uint64_t h, f, m; } dfl = { 0, 0, 0 };
	long sa[6] = { 17, (long)&dfl, 0, 8, 0, 0 };
	lkl_syscall(134, sa);
	nx2_set_hostname();
	int net = getenv("NX2TERM_NET") != NULL;
	if (net) {
		int nr = nx2k_net_start();
		check("Network device configured (virtio-net + NAT)", nr == 0);
		nx2k_net_guest_config();
		int64_t off = 0;
		check("Time synchronization (SNTP)", nx2k_time_sync("pool.ntp.org", &off) == 0 || nx2k_time_sync("time.cloudflare.com", &off) == 0);
		printf("       Host clock offset: %.3f s\n", off / 1e9);
	}

	if (nx2vt_init(&vt, COLS, ROWS, 1000))
		return 1;
	nx2vt_set_reply(&vt, reply, NULL);
	check("Login shell started on /dev/pts", start_shell() == 0);
	prompt_wait();
	if (getenv("NX2TERM_DEBUG")) {
		type("stty size\r");
		pump_ms(3000);
		char o2[4096];
		nx2_guest_exec("ps -e -o pid,ppid,pgid,sid,tpgid,tty,stat,wchan:20,comm; for p in /proc/[0-9]*; do echo \"$p $(tr '\\0' ' ' < $p/cmdline) | $(grep -E '^(State|SigIgn|SigBlk|SigPnd|ShdPnd)' $p/status | tr '\\n' ' ')\"; done; stty -a < /dev/pts/0", o2, sizeof(o2));
		fprintf(stderr, "%s\n", o2);
		dump();
		return 2;
	}
	check("Prompt displayed", screen_has("]#"));
	check("Hostname in prompt", screen_has("@nx2pc"));
	if (getenv("NX2TERM_NET_ONLY"))
		goto netpart;
	check("Window size (stty size)", run("stty size", "32 106", 10000));
	check("Pipe", run("echo hello | tr a-z A-Z", "HELLO", 10000));
	/* Tab completion: "ech<Tab>" must become "echo " */
	type("ech\t");
	pump_ms(1500);
	type("tab-ok\r");
	pump_ms(1500);
	check("Tab completion", screen_has("echo tab-ok") && line_is("tab-ok"));
	/* history: Up brings the last line back */
	type("\x1b[A");
	pump_ms(1000);
	char line[COLS * 4 + 1];
	nx2vt_row_text(&vt, vt.c.y, line, sizeof(line));
	check("History via Up arrow", strstr(line, "echo tab-ok") != NULL);
	type("\x15");   /* ^U: clear the line */
	check("Redirection", run("seq 1 5 > /tmp/z; echo lines-$(wc -l < /tmp/z) sum-$(paste -sd+ /tmp/z | bash -c 'read l; echo $((l))')", "lines-5 sum-15", 10000));
	check("Shell script with argument",
	      run("printf '#!/bin/bash\\necho \"Script $1 $#\"\\n' > /tmp/s.sh; chmod +x /tmp/s.sh; /tmp/s.sh runs", "Script runs 1", 10000));
	type("sleep 100\r");
	pump_ms(1500);
	type("\x03");
	check("Ctrl+C ends the foreground process", run("echo after-sigint $?", "after-sigint 130", 8000));
	check("Background job", run("sleep 50 &", "[1]", 8000));
	check("jobs", run("jobs", "Running", 8000));
	check("kill %1", run("kill %1; wait; echo job-$((1+1))", "job-2", 8000));
	type("sleep 60\r");
	pump_ms(1500);
	type("\x1a");
	check("Ctrl+Z suspends the process", wait_for("Stopped", 8000));
	type("fg\r");
	pump_ms(1500);
	type("\x03");
	check("fg and Ctrl+C", run("echo fg-$((2+2))", "fg-4", 8000));
	run("printf '\\e[31mRED\\e[0m \\e[1;44mBLUE\\e[0m\\n'; echo color-$((3+3))", "color-6", 8000);
	int red = 0, blue = 0;
	for (int y = 0; y < ROWS; y++)
		for (int x = 0; x + 3 < COLS; x++) {
			const struct nx2vt_cell *c = nx2vt_view_cell(&vt, x, y);
			if (c->ch == 'R' && nx2vt_view_cell(&vt, x + 1, y)->ch == 'E' && c->fg == 1)
				red = 1;
			if (c->ch == 'B' && nx2vt_view_cell(&vt, x + 1, y)->ch == 'L' && c->bg == 4 && (c->attr & NX2VT_BOLD))
				blue = 1;
		}
	check("ANSI colors (SGR)", red && blue);
	check("UTF-8 (umlauts, €)", run("echo 'äöü ÄÖÜ ß €'; echo u-$((4+4))", "u-8", 8000) && line_is("äöü ÄÖÜ ß €"));
	check("Directory navigation", run("cd /etc && pwd && ls -d pacman.conf && echo nav-$((6+6))", "nav-12", 8000) && line_is("/etc") && line_is("pacman.conf"));
	check("File management",
	      run("mkdir -p /tmp/d && touch /tmp/d/a && mv /tmp/d/a /tmp/d/b && cp /tmp/d/b /tmp/d/c && ls /tmp/d | tr '\\n' ' ' && rm -r /tmp/d && echo; echo file-$((5+5))",
		  "file-10", 8000) && screen_has("b c"));
	check("ps lists session with TTY", run("ps -o tty=,comm= -p $$", "pts/", 15000));
	/* full-screen program: alternate screen, cursor addressing */
	type("top -d 1\r");
	int topok = wait_for("Tasks:", 30000) && screen_has("PID USER") && screen_has("COMMAND");
	check("top (full screen, cursor addressing)", topok);
	if (argc > 1)
		write_ppm(argv[1]);
	type("q");
	pump_ms(1500);
	check("top exited and prompt restored", run("echo top-$((9+9))", "top-18", 8000));
	/* a program that uses the alternate screen (smcup/rmcup from terminfo) */
	type("tput smcup; echo IM-ALT-$((5*5)); sleep 2; tput rmcup\r");
	check("alternate screen (tput smcup)", wait_for("IM-ALT-25", 15000) && vt.alt_active);
	check("Return from alternate screen", run("echo alt-$((6*6))", "alt-36", 15000) && !vt.alt_active);
	check("Python", run("python3 -c 'print(6*7, \"py\")'", "42 py", 60000));
	check("clear", run("clear; echo clear-$((1+2))", "clear-3", 8000) && vt.c.y <= 2);
netpart:
	if (net) {
		check("IP address 10.0.2.15", run("ip -4 -o addr show eth0; echo n-$((1+3))", "n-4", 15000) && screen_has("10.0.2.15/24"));
		check("DNS (getent)", run("getent hosts archlinuxarm.org >/dev/null && echo dns-$((2+3))", "dns-5", 30000));
		check("HTTPS (curl)", run("curl -sSL -o /dev/null -w 'http-%{http_code}\\n' https://archlinuxarm.org/", "http-200", 60000));
		char year[8];
		time_t now = time(NULL);
		strftime(year, sizeof(year), "%Y", gmtime(&now));
		char cmd[64], want[16];
		snprintf(want, sizeof(want), "year-%s", year);
		snprintf(cmd, sizeof(cmd), "echo year-$(date -u +%%Y)");
		check("Guest time", run(cmd, want, 8000));
		run("clear", "]#", 5000);
		/* a lock left by an interrupted earlier run (no pacman runs now) */
		run("rm -f /var/lib/pacman/db.lck; echo lck-$((2+9))", "lck-11", 8000);
		check("pacman -Sy", run("pacman -Sy --noconfirm >/tmp/sy.log 2>&1; echo sy-$?-$((3+3))", "sy-0-6", 300000));
		if (!screen_has("sy-0-6")) {
			run("tail -8 /tmp/sy.log; echo log-$((9+9))", "log-18", 10000);
			dump();
		}
		check("pacman -S nano less", run("pacman -S --noconfirm --needed nano less >/tmp/s.log 2>&1; echo inst-$?-$((4+4))", "inst-0-8", 300000));
		if (!screen_has("inst-0-8")) {
			run("tail -8 /tmp/s.log; echo log-$((9+8))", "log-17", 10000);
			dump();
		}
		run("clear", "]#", 5000);
		/* nano: write a file, save (^O Enter), leave (^X) */
		type("nano /tmp/n.txt\r");
		int nano_up = wait_for("GNU nano", 30000);
		check("nano starts in full screen", nano_up);
		if (nano_up) {
			type("Hello from nano äöü");
			pump_ms(800);
			type("\x0f");   /* ^O write out */
			pump_ms(800);
			type("\r");
			pump_ms(800);
			type("\x18");   /* ^X exit */
			pump_ms(1500);
		}
		check("nano saved the file", run("cat /tmp/n.txt; echo nano-$((7+7))", "nano-14", 8000) && line_is("Hello from nano äöü"));
		type("less /etc/pacman.conf\r");
		int less_up = wait_for("[options]", 15000) && vt.alt_active;
		check("less displays file (alternate screen)", less_up);
		type("q");
		pump_ms(1000);
		check("less exited", run("echo less-$((8+8))", "less-16", 8000) && !vt.alt_active);
		check("pacman -R nano", run("pacman -R --noconfirm nano >/tmp/r.log 2>&1; hash -r; command -v nano || echo gone-$?-$((6+6))", "gone-1-12", 120000));
		run("clear", "]#", 5000);
	}
	nx2_session_resize(&ses, 80, 24);
	check("SIGWINCH/resize", run("stty size", "24 80", 8000));
	nx2_session_resize(&ses, COLS, ROWS);
	type("history -a; exit\r");
	int ended = 0;
	for (int t = 0; t < 15000 && !(ended = nx2_session_poll(&ses)); t += 100)
		pump_ms(100);
	check("exit terminates shell (status 0)", ended && ses.status == 0);
	nx2_session_stop(&ses, 1000);

	/* a new login: the history of the first is there */
	check("Second session", start_shell() == 0);
	prompt_wait();
	check("History saved (~/.bash_history)", run("grep -q 'echo tab-ok' ~/.bash_history && echo hist-$((1+1))", "hist-2", 8000));
	/* ordered stop with a background job: SIGHUP reaches the job too */
	run("sleep 1000 & echo bg-$((7+7))", "bg-14", 8000);
	uint64_t t0 = nx2h_monotonic_ns();
	nx2_session_stop(&ses, 5000);
	check("Exit via SIGHUP with background job", ses.ended && nx2h_monotonic_ns() - t0 < 6000000000ULL);
	/* nothing of the session may still run */
	char out[256];
	int st = nx2_guest_exec("echo $(ps -e -o tty= | grep -c pts) $(ps -e -o comm= | grep -c '^sleep$')", out, sizeof(out));
	check("No session processes left (pts, sleep)", st == 0 && !strncmp(out, "0 0", 3));
	if (strncmp(out, "0 0", 3))
		fprintf(stderr, "ps: %s\n", out);

	lkl_sys_umount("/run", 0);
	lkl_sys_umount("/tmp", 0);
	lkl_sys_umount("/dev/pts", 0);
	lkl_sys_umount("/dev", 0);
	lkl_sys_umount("/sys", 0);
	lkl_sys_umount("/proc", 0);
	long ro = lkl_sys_mount(NULL, "/", NULL, 32 | 1 /* MS_REMOUNT | MS_RDONLY */, NULL);
	check("Root remounted read-only (clean journal)", ro == 0);
	lkl_sys_sync();
	nx2_image_cache_clear();
	nx2k_stop();
	nx2_test_metrics(b, "end");
	nx2_blk_close(b);
	printf("%d of %d checks passed\n", checks - failures, checks);
	nx2diag_close("nx2term");
	return failures ? 1 : 0;
}
