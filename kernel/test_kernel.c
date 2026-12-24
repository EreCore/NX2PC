/* SPDX-License-Identifier: GPL-2.0-or-later
 * Boots LKL on nx2host (sandbox) and exercises what the desktop will need
 * from the kernel: files, /proc, devtmpfs, PTYs, pipes, Unix sockets, epoll,
 * eventfd, timerfd, inotify, memfd. Measures boot time and syscall cost. */
#include <lkl.h>
#include <stdio.h>
#include <string.h>
#include "nx2diag.h"
#include "nx2host.h"
#include "nx2kernel.h"

#define T_IN_CREATE 0x100
#define T_TIOCGPTN 0x80045430
#define T_TIOCSPTLCK 0x40045431

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); \
	fputc('\n', stderr); } } while (0)

int main(int argc, char **argv)
{
	if (nx2h_init())
		return 1;
	char dir[512];
	snprintf(dir, sizeof(dir), "%s/diag", argc > 1 ? argv[1] : ".");
	struct nx2diag_options o = { .directory = dir, .app = "NX2PC", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = nx2h_info()->host_title,
				     .echo_stderr = 0 };
	nx2diag_open(&o, NULL);
	uint64_t t0 = nx2h_monotonic_ns();
	CHECK(nx2k_start(64ULL << 20, NULL) == 0, "kernel start");
	double boot_ms = (nx2h_monotonic_ns() - t0) / 1e6;

	long r;
	CHECK(lkl_sys_mkdir("/proc", 0555) == 0, "mkdir /proc");
	CHECK((r = lkl_sys_mount("proc", "/proc", "proc", 0, NULL)) == 0, "mount proc %ld", r);
	r = lkl_sys_mkdir("/dev", 0755);
	CHECK(r == 0 || r == -17, "mkdir /dev %ld", r);
	CHECK((r = lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL)) == 0, "mount devtmpfs %ld", r);
	lkl_sys_mkdir("/dev/pts", 0755);
	CHECK((r = lkl_sys_mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=0666")) == 0, "mount devpts %ld", r);
	CHECK(lkl_sys_mkdir("/tmp", 01777) == 0, "mkdir /tmp");
	CHECK((r = lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL)) == 0, "mount tmpfs %ld", r);

	char buf[512] = {0};
	int fd = lkl_sys_open("/proc/version", LKL_O_RDONLY, 0);
	CHECK(fd >= 0, "open /proc/version %d", fd);
	r = lkl_sys_read(fd, buf, sizeof(buf) - 1);
	CHECK(r > 0 && strstr(buf, "Linux version 6.18"), "version: %s", buf);
	lkl_sys_close(fd);
	char *nl = strchr(buf, '\n');
	if (nl) *nl = 0;
	printf("KERNEL %s\n", buf);

	fd = lkl_sys_open("/tmp/datei", LKL_O_CREAT | LKL_O_RDWR, 0644);
	CHECK(fd >= 0 && lkl_sys_write(fd, "hallo", 5) == 5, "write");
	CHECK(lkl_sys_lseek(fd, 0, LKL_SEEK_SET) == 0 && lkl_sys_read(fd, buf, 5) == 5 && !memcmp(buf, "hallo", 5), "read back");
	lkl_sys_close(fd);

	int p[2];
	CHECK(lkl_sys_pipe2(p, 0) == 0 && lkl_sys_write(p[1], "x", 1) == 1 && lkl_sys_read(p[0], buf, 1) == 1, "pipe");
	int sv[2];
	CHECK(lkl_sys_socketpair(LKL_AF_UNIX, LKL_SOCK_STREAM, 0, sv) == 0, "socketpair");
	CHECK(lkl_sys_write(sv[0], "abc", 3) == 3 && lkl_sys_read(sv[1], buf, 3) == 3, "unix socket io");

	int ep = lkl_sys_epoll_create1(0);
	struct lkl_epoll_event ev = { .events = LKL_EPOLLIN, .data = 7 }, out[2];
	CHECK(ep >= 0 && lkl_sys_epoll_ctl(ep, LKL_EPOLL_CTL_ADD, p[0], &ev) == 0, "epoll add");
	lkl_sys_write(p[1], "y", 1);
	CHECK(lkl_sys_epoll_pwait(ep, out, 2, 100, NULL, 8) == 1 && out[0].data == 7, "epoll wait");

	int efd = lkl_sys_eventfd2(0, 0);
	CHECK(efd >= 0, "eventfd %d", efd);
	int tfd = lkl_sys_timerfd_create(LKL_CLOCK_MONOTONIC, 0);
	struct lkl_itimerspec its = { .it_value = { 0, 20 * 1000 * 1000 } };
	CHECK(tfd >= 0 && lkl_sys_timerfd_settime(tfd, 0, (void *)&its, NULL) == 0, "timerfd");
	uint64_t ticks = 0;
	uint64_t tw = nx2h_monotonic_ns();
	CHECK(lkl_sys_read(tfd, (void *)&ticks, 8) == 8 && ticks == 1, "timerfd expiry");
	double tfd_ms = (nx2h_monotonic_ns() - tw) / 1e6;
	CHECK(tfd_ms > 15 && tfd_ms < 200, "timerfd took %.1f ms", tfd_ms);

	int in = lkl_sys_inotify_init1(0);
	CHECK(in >= 0 && lkl_sys_inotify_add_watch(in, "/tmp", T_IN_CREATE) >= 0, "inotify");
	int mfd = lkl_sys_memfd_create("wl_shm", 0);
	CHECK(mfd >= 0 && lkl_sys_ftruncate(mfd, 65536) == 0, "memfd %d", mfd);

	int ptm = lkl_sys_open("/dev/ptmx", LKL_O_RDWR | LKL_O_NOCTTY, 0);
	unsigned int ptn = 99;
	CHECK(ptm >= 0 && lkl_sys_ioctl(ptm, T_TIOCGPTN, (long)&ptn) == 0, "ptmx %d", ptm);
	int unlock = 0;
	lkl_sys_ioctl(ptm, T_TIOCSPTLCK, (long)&unlock);
	char pts[32];
	snprintf(pts, sizeof(pts), "/dev/pts/%u", ptn);
	int pt = lkl_sys_open(pts, LKL_O_RDWR | LKL_O_NOCTTY, 0);
	CHECK(pt >= 0 && lkl_sys_write(ptm, "ls\n", 3) == 3, "pty slave %s %d", pts, pt);
	r = lkl_sys_read(pt, buf, sizeof(buf));
	CHECK(r == 3 && !memcmp(buf, "ls\n", 3), "pty line discipline %ld", r);

	/* syscall cost: getppid (no work in the kernel) */
	const int N = 20000;
	uint64_t ts = nx2h_monotonic_ns();
	for (int i = 0; i < N; i++)
		lkl_sys_getppid();
	double ns_per = (double)(nx2h_monotonic_ns() - ts) / N;

	uint32_t kt, kp;
	nx2k_stats(&kt, &kp);
	printf("KERNEL boot=%.1f ms kernel_threads=%u (peak %u) syscall=%.0f ns (lkl_sys_getppid, %s)\n",
	       boot_ms, kt, kp, ns_per, nx2h_info()->platform);
	NX2_LOGI(TEST, 1, "boot=%.1f ms kthreads=%u syscall=%.0f ns", boot_ms, kt, ns_per);

	/* The console's end: root read-only, then the network device goes. It
	 * must be off its driver before its memory is freed. */
	CHECK((r = nx2k_net_start()) == 0, "network %ld", r);
	CHECK(lkl_netdev_get_ifindex(0) > 0, "no eth0");
	CHECK((r = lkl_sys_mount(NULL, "/", NULL, LKL_MS_REMOUNT | LKL_MS_RDONLY, NULL)) == 0, "root read-only %ld", r);
	CHECK((r = lkl_sys_mkdir("/sysfs", 0700)) == -LKL_EROFS, "root still writable %ld", r);
	nx2k_net_stop();
	CHECK((r = lkl_netdev_get_ifindex(0)) == -LKL_ENODEV, "network device still bound %ld", r);
	nx2k_stop();
	/* every host thread of the kernel is released after the stop, the
	 * detached ones included (0.2.3: they used to be kept on Horizon) */
	struct nx2h_stats hs;
	for (int i = 0; i < 100; i++) {
		nx2h_stats(&hs);
		if (!hs.threads)
			break;
		nx2h_sleep_ns(10000000);
	}
	CHECK(hs.threads == 0, "host threads left after the kernel stopped: %d (peak %d)", hs.threads, hs.threads_peak);
	CHECK(nx2h_thread_selftest() == 1, "thread id: create == self inside the thread");
	nx2h_report("kernel test");
	nx2diag_close(NULL);
	printf("%s: %d checks, %d failures\n", failures ? "FEHLER" : "OK", checks, failures);
	return failures != 0;
}
