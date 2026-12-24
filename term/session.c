/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "session.h"

#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include "rt.h"
#include "nx2diag.h"
#include "nx2host.h"

#define T_TCGETS 0x5401
#define T_TCSETS 0x5402
#define T_TIOCSWINSZ 0x5414
#define T_TIOCGPTN 0x80045430
#define T_TIOCSPTLCK 0x40045431
#define T_IUTF8 0x4000
#define E_AGAIN 11
#define E_INTR 4

struct k_termios { uint32_t iflag, oflag, cflag, lflag; uint8_t line, cc[19]; };
struct k_winsize { uint16_t row, col, xpixel, ypixel; };

void nx2_set_hostname(void)
{
	char name[65] = "nx2pc";
	int fd = (int)lkl_sys_open("/etc/hostname", LKL_O_RDONLY, 0);
	if (fd >= 0) {
		long n = lkl_sys_read(fd, name, sizeof(name) - 1);
		lkl_sys_close(fd);
		if (n > 0) {
			name[n] = 0;
			name[strcspn(name, " \t\r\n")] = 0;
		}
		if (!name[0])
			strcpy(name, "nx2pc");
	}
	lkl_sys_sethostname(name, (int)strlen(name));
}

int nx2_session_start(struct nx2_session *s, int cols, int rows, const char *shell)
{
	memset(s, 0, sizeof(*s));
	s->master = -1;
	s->cols = cols;
	s->rows = rows;
	long m = lkl_sys_open("/dev/ptmx", LKL_O_RDWR | LKL_O_NOCTTY | LKL_O_NONBLOCK | LKL_O_CLOEXEC, 0);
	if (m < 0) {
		NX2_LOGE(PROC, 8100, "terminal: /dev/ptmx: %ld", m);
		s->ended = 1;
		s->status = -1;
		return (int)m;
	}
	int unlock = 0, n = -1;
	long r = lkl_sys_ioctl((int)m, T_TIOCSPTLCK, (long)&unlock);
	if (!r)
		r = lkl_sys_ioctl((int)m, T_TIOCGPTN, (long)&n);
	if (r < 0) {
		NX2_LOGE(PROC, 8101, "terminal: pty setup: %ld", r);
		lkl_sys_close((int)m);
		s->ended = 1;
		s->status = -1;
		return (int)r;
	}
	s->master = (int)m;
	s->pts = n;
	/* UTF-8 aware erase in canonical mode (backspace over ä removes both bytes) */
	struct k_termios t;
	if (!lkl_sys_ioctl(s->master, T_TCGETS, (long)&t)) {
		t.iflag |= T_IUTF8;
		lkl_sys_ioctl(s->master, T_TCSETS, (long)&t);
	}
	nx2_session_resize(s, cols, rows);

	/* the guest opens the slave and becomes its session leader */
	char script[256];
	snprintf(script, sizeof(script), "cd /root 2>/dev/null; exec /usr/bin/setsid -c %s -l 0<>/dev/pts/%d 1>&0 2>&0", shell, n);
	char *argv[] = { "bash", "-c", script, NULL };
	/* MALLOC_ARENA_MAX: see gfx/display.c (nx2_gfx_launch) */
	char *envp[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "TERM=xterm-256color", "MALLOC_ARENA_MAX=2",
			 "COLORTERM=truecolor", "LANG=en_US.UTF-8", "USER=root", "LOGNAME=root", "SHELL=/usr/bin/bash",
			 "NX2LINUX=" NX2_VERSION, NULL };
	s->pid = nx2_spawn_session("/usr/bin/bash", argv, envp);
	if (s->pid < 0) {
		NX2_LOGE(PROC, 8102, "terminal: shell start: %ld", s->pid);
		lkl_sys_close(s->master);
		s->master = -1;
		s->ended = 1;
		s->status = -1;
		return (int)s->pid;
	}
	NX2_LOGI(PROC, 8103, "terminal: %s on /dev/pts/%d, pid %ld, %dx%d", shell, n, s->pid, cols, rows);
	return 0;
}

long nx2_session_read(struct nx2_session *s, char *buf, size_t size)
{
	if (s->master < 0)
		return -5;
	long n = lkl_sys_read(s->master, buf, size);
	if (n == -E_AGAIN || n == -E_INTR)
		return 0;
	return n;
}

long nx2_session_write(struct nx2_session *s, const char *buf, size_t len)
{
	size_t done = 0;
	for (int tries = 0; done < len && s->master >= 0 && tries < 200;) {
		long n = lkl_sys_write(s->master, buf + done, len - done);
		if (n > 0) {
			done += (size_t)n;
			tries = 0;
		} else if (n == -E_AGAIN || n == -E_INTR) {
			nx2h_sleep_ns(5000000);   /* the shell has not read yet */
			tries++;
		} else {
			return done ? (long)done : n;
		}
	}
	return (long)done;
}

void nx2_session_resize(struct nx2_session *s, int cols, int rows)
{
	s->cols = cols;
	s->rows = rows;
	struct k_winsize w = { (uint16_t)rows, (uint16_t)cols, 0, 0 };
	if (s->master >= 0)
		lkl_sys_ioctl(s->master, T_TIOCSWINSZ, (long)&w);
}

int nx2_session_poll(struct nx2_session *s)
{
	if (s->ended || s->pid <= 0)
		return 1;
	int wst = 0;
	nx2_reap_orphans();
	long w = nx2_wait_child(s->pid, &wst, 1 /* WNOHANG */);
	if (w == s->pid || w == -10 /* ECHILD */) {
		s->ended = 1;
		s->status = w == s->pid ? ((wst & 0x7f) ? 128 + (wst & 0x7f) : (wst >> 8) & 0xff) : -1;
		NX2_LOGI(PROC, 8104, "terminal: shell ended with %d", s->status);
		nx2_reap_threads();
		return 1;
	}
	return 0;
}

void nx2_session_stop(struct nx2_session *s, int wait_ms)
{
	if (s->pid > 0) {
		/* as a closed terminal: the session leader (and with it its jobs)
		 * gets SIGHUP; bash saves its history on SIGHUP */
		if (!s->ended) {
			lkl_sys_kill((int)s->pid, 1);
			lkl_sys_kill((int)s->pid, 18);
		}   /* SIGCONT, in case it was stopped */
		/* A job in another process group may still be inside exec when
		 * bash exits. Track descendants as in nx2_gfx_stop, including
		 * threads that have not yet published their guest PID. */
		int hung_up = 0;
		for (int t = 0; t < wait_ms + 2000; t += 20) {
			nx2_session_poll(s);
			nx2_reap_orphans();
			nx2_reap_threads();
			int sig = t >= wait_ms ? 9 : (s->ended && !hung_up ? 1 : 0);
			int alive = nx2_signal_session((int)s->pid, sig);
			if (s->ended && !alive && !nx2_session_pending((int)s->pid))
				break;
			if (sig == 1 && alive)
				hung_up = 1;
			if (sig == 9 && t - wait_ms < 20 && alive)
				NX2_LOGW(PROC, 8105, "terminal: SIGKILL to remaining jobs of session %ld", s->pid);
			char tmp[512];
			nx2_session_read(s, tmp, sizeof(tmp));   /* keep the pty drained */
			nx2h_sleep_ns(20000000);
		}
	}
	if (s->master >= 0) {
		lkl_sys_close(s->master);
		s->master = -1;
	}
}
