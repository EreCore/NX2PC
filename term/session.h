/* SPDX-License-Identifier: GPL-2.0-or-later
 * A login shell of the guest on a pseudo terminal of the LKL kernel: the
 * guest opens /dev/pts/N itself and becomes session leader with it as its
 * controlling terminal (setsid -c), so job control, ^C/^Z and SIGWINCH are
 * the kernel's own. The host only reads and writes the master side.
 */
#ifndef NX2_SESSION_H
#define NX2_SESSION_H
#include <stddef.h>

struct nx2_session {
	int master;        /* LKL fd of /dev/ptmx, -1 when closed */
	int pts;           /* N of /dev/pts/N */
	long pid;          /* the first guest process (bash -c ... exec setsid) */
	int cols, rows;
	int ended, status; /* status as a shell exit code (128+signal) */
};

/* starts "setsid -c <shell> -l" on a new pty; 0 or -errno */
int nx2_session_start(struct nx2_session *s, int cols, int rows, const char *shell);
/* non-blocking: bytes read (0 none), -5 (EIO) once every slave is closed */
long nx2_session_read(struct nx2_session *s, char *buf, size_t size);
/* writes all of buf (short waits when the pty is full); bytes written or -errno */
long nx2_session_write(struct nx2_session *s, const char *buf, size_t len);
void nx2_session_resize(struct nx2_session *s, int cols, int rows);
/* 1 once the shell has ended (reaped), 0 while it runs */
int nx2_session_poll(struct nx2_session *s);
/* hang up (SIGHUP to the session as on a closed terminal), wait up to
 * wait_ms for it to end, then SIGKILL what is left of the session */
void nx2_session_stop(struct nx2_session *s, int wait_ms);
/* the guest's hostname from /etc/hostname (or "nx2pc"), set in the kernel */
void nx2_set_hostname(void);
#endif
