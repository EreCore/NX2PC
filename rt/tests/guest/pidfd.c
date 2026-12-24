/* SPDX-License-Identifier: GPL-2.0-or-later
 * A child made with CLONE_PIDFD. Qt starts every program this way and learns
 * from the descriptor that the program has ended. Without a descriptor it
 * waits for good: the panel kept its programs as zombies and Dolphin stayed
 * for a minute after its window had closed. Same results on Linux. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifndef P_PIDFD
#define P_PIDFD 3
#endif
#ifndef CLONE_PIDFD
#define CLONE_PIDFD 0x1000
#endif
static int bad;
#define T(ok, ...) do { int o_ = !!(ok); bad += !o_; printf("%s ", o_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static volatile int shared;
static int child(void *arg) { shared = 1; usleep(40000); _exit((int)(intptr_t)arg); }
static int leave_exec(void *arg) { (void)arg; execl("/bin/sh", "sh", "-c", "sleep 0.1; exit 9", (char *)0); _exit(127); }

static volatile int stop;
static void *busy(void *arg)
{
	volatile char *p = malloc(70000);
	while (!stop) {
		p[rand() % 70000]++;
		poll(NULL, 0, 5);   /* as threads of real programs wait */
	}
	return arg;
}

/* the descriptor tells of the end, once, with the right status */
static void check(const char *what, long pid, int fd, int status)
{
	char link[64] = "", path[64];
	T(pid > 0 && fd >= 0, "%s: pid %s, descriptor %s", what, pid > 0 ? "given" : "missing", fd >= 0 ? "given" : "missing");
	if (pid <= 0)
		return;
	if (fd < 0) {
		waitpid((pid_t)pid, NULL, 0);
		return;
	}
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	if (readlink(path, link, sizeof(link) - 1) < 0)
		link[0] = 0;
	T(strstr(link, "pidfd"), "%s: it is a pidfd (%s)", what, strstr(link, "pidfd") ? "yes" : link);
	T(fcntl(fd, F_GETFD) & FD_CLOEXEC, "%s: closed on exec", what);
	struct pollfd p = { fd, POLLIN, 0 };
	double t = now();
	int r = poll(&p, 1, 3000);
	T(r == 1 && (p.revents & POLLIN), "%s: poll tells of the end (%s)", what, r == 1 ? "in time" : "never");
	siginfo_t si = { 0 };
	r = waitid(P_PIDFD, (id_t)fd, &si, WEXITED | WNOHANG);
	T(!r && si.si_pid == pid && si.si_code == CLD_EXITED && si.si_status == status, "%s: waitid gives pid and status %d", what, si.si_status);
	T(waitpid((pid_t)pid, NULL, WNOHANG) == -1 && errno == ECHILD, "%s: nothing left to reap", what);
	T(now() - t < 2500, "%s: without delay", what);
	close(fd);
}

int main(void)
{
	static char stack[65536] __attribute__((aligned(16)));
	setvbuf(stdout, NULL, _IOLBF, 0);
	int r = waitid(P_PIDFD, INT_MAX, NULL, WEXITED | WNOHANG);
	T(r == -1 && errno == EBADF, "the kernel says that it knows pidfds");

	int fd = -1;
	long pid = syscall(SYS_clone, CLONE_PIDFD | SIGCHLD, 0, &fd, 0, 0);   /* fork */
	if (!pid) {
		usleep(40000);
		_exit(5);
	}
	check("fork", pid, fd, 5);

	fd = -1;
	shared = 0;
	pid = clone(child, stack + sizeof(stack), CLONE_PIDFD | CLONE_VM | CLONE_VFORK | SIGCHLD, (void *)6, &fd, NULL, NULL);
	T(shared == 1, "vfork: the parent waited, one memory");
	check("vfork", pid, fd, 6);

	fd = -1;   /* what QProcess does: vfork, then another program */
	pid = clone(leave_exec, stack + sizeof(stack), CLONE_PIDFD | CLONE_VM | CLONE_VFORK | SIGCHLD, NULL, &fd, NULL, NULL);
	check("vfork and exec", pid, fd, 9);

	fd = -1;
	int tid = -1;
	struct { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls; } a = {
		CLONE_PIDFD | CLONE_PARENT_SETTID, (uintptr_t)&fd, 0, (uintptr_t)&tid, SIGCHLD, 0, 0, 0 };
	pid = syscall(SYS_clone3, &a, sizeof(a));
	if (!pid)
		_exit(8);
	if (pid < 0 && errno == ENOSYS) {
		printf("ok   clone3: not there, programs use clone\n");
	} else {
		T(tid == pid, "clone3: parent_tid beside the descriptor");
		check("clone3", pid, fd, 8);
	}

	/* the panel and the browser have many threads: their memory is saved
	 * for the child and put back before the parent goes on */
	pthread_t th[3];
	for (int i = 0; i < 3; i++)
		pthread_create(&th[i], NULL, busy, NULL);
	usleep(20000);
	fd = -1;
	pid = syscall(SYS_clone, CLONE_PIDFD | SIGCHLD, 0, &fd, 0, 0);
	if (!pid) {
		usleep(40000);
		_exit(4);
	}
	check("fork beside threads", pid, fd, 4);
	fd = -1;
	pid = clone(leave_exec, stack + sizeof(stack), CLONE_PIDFD | CLONE_VM | CLONE_VFORK | SIGCHLD, NULL, &fd, NULL, NULL);
	check("vfork and exec beside threads", pid, fd, 9);
	/* The child gets its turn although the parent is hardly ever quiet: it
	 * asked for it only once, and most of these ended when the threads did. */
	double longest = 0;
	for (int i = 0; i < 8; i++) {
		double t = now();
		pid = fork();
		if (!pid) {
			usleep(5000);
			_exit(3);
		}
		int st = 0;
		while (waitpid((pid_t)pid, &st, WNOHANG) == 0 && now() - t < 2000)
			usleep(2000);
		if (now() - t > longest)
			longest = now() - t;
		if (longest >= 2000)
			break;
	}
	T(longest < 1000, "eight forks beside threads: each child ran (%s)", longest < 1000 ? "at once" : "one waited");
	stop = 1;
	for (int i = 0; i < 3; i++)
		pthread_join(th[i], NULL);

	/* the two share one argument in clone(): Linux refuses */
	fd = -1;
	pid = syscall(SYS_clone, CLONE_PIDFD | CLONE_PARENT_SETTID | SIGCHLD, 0, &fd, 0, 0);
	if (!pid)
		_exit(0);
	T(pid == -1 && errno == EINVAL, "descriptor and parent_tid together: refused");
	if (pid > 0)
		waitpid((pid_t)pid, NULL, 0);

	/* one after the other leaves nothing behind */
	int first = -1, last = -1;
	for (int i = 0; i < 20; i++) {
		fd = -1;
		pid = clone(child, stack + sizeof(stack), CLONE_PIDFD | CLONE_VM | CLONE_VFORK | SIGCHLD, (void *)0, &fd, NULL, NULL);
		if (pid <= 0 || fd < 0) { last = -2; break; }
		if (!i) first = fd;
		last = fd;
		siginfo_t si;
		waitid(P_PIDFD, (id_t)fd, &si, WEXITED);
		close(fd);
	}
	T(first >= 0 && first == last, "many: the same descriptor each time");
	printf("%s: %d failures\n", bad ? "PIDFD-ERROR" : "PIDFD-OK", bad);
	return bad ? 1 : 0;
}
