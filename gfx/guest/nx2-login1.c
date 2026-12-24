#define _GNU_SOURCE
/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2-login1 - org.freedesktop.login1 for NX2Linux (guest program, sd-bus).
 *
 * systemd-logind needs systemd as PID 1; NX2Linux has none. KWin's DRM
 * backend and Plasma need a login session: KWin takes control of the
 * session and gets its devices (/dev/dri/card0, /dev/input/event*) from
 * TakeDevice, as with logind. This service offers one always-active session
 * "1" of root on seat0 with the parts of the interface KWin and Plasma use.
 * It opens the device files itself and hands the descriptors over (the
 * first opener of a DRM device is its master, as with logind).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <systemd/sd-bus.h>

#define SESSION "/org/freedesktop/login1/session/_31"
#define SEAT "/org/freedesktop/login1/seat/seat0"
#define USER "/org/freedesktop/login1/user/_0"

static char session_type[32] = "wayland";
static int locked, idle;

/* ---- Manager ---- */
static int m_session(sd_bus_message *m, void *u, sd_bus_error *e) { return sd_bus_reply_method_return(m, "o", SESSION); }
static int m_user(sd_bus_message *m, void *u, sd_bus_error *e) { return sd_bus_reply_method_return(m, "o", USER); }
static int m_seat(sd_bus_message *m, void *u, sd_bus_error *e) { return sd_bus_reply_method_return(m, "o", SEAT); }
static int m_list_sessions(sd_bus_message *m, void *u, sd_bus_error *e)
{
	return sd_bus_reply_method_return(m, "a(susso)", 1, "1", 0, "root", "seat0", SESSION);
}
static int m_list_seats(sd_bus_message *m, void *u, sd_bus_error *e)
{
	return sd_bus_reply_method_return(m, "a(so)", 1, "seat0", SEAT);
}
static int m_list_users(sd_bus_message *m, void *u, sd_bus_error *e)
{
	return sd_bus_reply_method_return(m, "a(uso)", 1, 0, "root", USER);
}
static int m_inhibit(sd_bus_message *m, void *u, sd_bus_error *e)
{
	/* a pipe end the caller keeps while it inhibits */
	int p[2];
	if (pipe2(p, O_CLOEXEC) < 0)
		return -errno;
	close(p[0]);
	int r = sd_bus_reply_method_return(m, "h", p[1]);
	close(p[1]);
	return r;
}
static int m_can(sd_bus_message *m, void *u, sd_bus_error *e) { return sd_bus_reply_method_return(m, "s", "na"); }
static int m_nothing(sd_bus_message *m, void *u, sd_bus_error *e) { return sd_bus_reply_method_return(m, ""); }


/* ---- Session ---- */
static const char *device_path(unsigned major, unsigned minor, char *buf, size_t n)
{
	static const char *dirs[] = { "/dev/dri", "/dev/input", "/dev" };
	dev_t want = makedev(major, minor);
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		DIR *d = opendir(dirs[i]);
		struct dirent *de;
		while (d && (de = readdir(d))) {
			struct stat st;
			snprintf(buf, n, "%s/%s", dirs[i], de->d_name);
			if (!stat(buf, &st) && S_ISCHR(st.st_mode) && st.st_rdev == want) {
				closedir(d);
				return buf;
			}
		}
		if (d)
			closedir(d);
	}
	return NULL;
}

static int s_take_control(sd_bus_message *m, void *u, sd_bus_error *e)
{
	fprintf(stderr, "nx2-login1: TakeControl by %s\n", sd_bus_message_get_sender(m));
	return sd_bus_reply_method_return(m, "");
}
static int s_take_device(sd_bus_message *m, void *u, sd_bus_error *e)
{
	uint32_t major, minor;
	int r = sd_bus_message_read(m, "uu", &major, &minor);
	if (r < 0)
		return r;
	char path[300];
	if (!device_path(major, minor, path, sizeof(path)))
		return sd_bus_error_setf(e, "org.freedesktop.login1.DeviceNotFound", "no device %u:%u", major, minor);
	int fd = open(path, O_RDWR | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
	if (fd < 0)
		return sd_bus_error_set_errnof(e, errno, "open %s: %m", path);
	fprintf(stderr, "nx2-login1: TakeDevice %u:%u -> %s\n", major, minor, path);
	r = sd_bus_reply_method_return(m, "hb", fd, 0);   /* sd-bus sends a duplicate */
	close(fd);
	return r;
}
static int s_set_type(sd_bus_message *m, void *u, sd_bus_error *e)
{
	const char *t;
	int r = sd_bus_message_read(m, "s", &t);
	if (r >= 0)
		snprintf(session_type, sizeof(session_type), "%s", t);
	return sd_bus_reply_method_return(m, "");
}
static int s_set_flag(sd_bus_message *m, int *flag)
{
	int b = 0;
	sd_bus_message_read(m, "b", &b);
	*flag = b;
	return sd_bus_reply_method_return(m, "");
}
static int s_set_idle(sd_bus_message *m, void *u, sd_bus_error *e) { return s_set_flag(m, &idle); }
static int s_set_locked(sd_bus_message *m, void *u, sd_bus_error *e) { return s_set_flag(m, &locked); }

static int p_str(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		 sd_bus_error *e)
{
	return sd_bus_message_append(reply, "s", (const char *)u);
}
static int p_type(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		  sd_bus_error *e)
{
	return sd_bus_message_append(reply, "s", session_type);
}
static int p_true(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		  sd_bus_error *e)
{
	return sd_bus_message_append(reply, "b", 1);
}
static int p_false(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		   sd_bus_error *e)
{
	return sd_bus_message_append(reply, "b", 0);
}
static int p_flag(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		  sd_bus_error *e)
{
	return sd_bus_message_append(reply, "b", *(int *)u);
}
static int p_u(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
	       sd_bus_error *e)
{
	return sd_bus_message_append(reply, "u", (uint32_t)(uintptr_t)u);
}
static int p_leader(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		    sd_bus_error *e)
{
	return sd_bus_message_append(reply, "u", (uint32_t)getpid());
}
static int p_t0(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		sd_bus_error *e)
{
	return sd_bus_message_append(reply, "t", (uint64_t)0);
}
static int p_user(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		  sd_bus_error *e)
{
	return sd_bus_message_append(reply, "(uo)", 0, USER);
}
static int p_seat(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		  sd_bus_error *e)
{
	return sd_bus_message_append(reply, "(so)", "seat0", SEAT);
}
static int p_session(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		     sd_bus_error *e)
{
	return sd_bus_message_append(reply, "(so)", "1", SESSION);
}
static int p_sessions(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply, void *u,
		      sd_bus_error *e)
{
	return sd_bus_message_append(reply, "a(so)", 1, "1", SESSION);
}

static const sd_bus_vtable manager_vt[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("GetSession", "s", "o", m_session, 0),
	SD_BUS_METHOD("GetSessionByPID", "u", "o", m_session, 0),
	SD_BUS_METHOD("GetUser", "u", "o", m_user, 0),
	SD_BUS_METHOD("GetUserByPID", "u", "o", m_user, 0),
	SD_BUS_METHOD("GetSeat", "s", "o", m_seat, 0),
	SD_BUS_METHOD("ListSessions", "", "a(susso)", m_list_sessions, 0),
	SD_BUS_METHOD("ListSeats", "", "a(so)", m_list_seats, 0),
	SD_BUS_METHOD("ListUsers", "", "a(uso)", m_list_users, 0),
	SD_BUS_METHOD("Inhibit", "ssss", "h", m_inhibit, 0),
	SD_BUS_METHOD("CanPowerOff", "", "s", m_can, 0),
	SD_BUS_METHOD("CanReboot", "", "s", m_can, 0),
	SD_BUS_METHOD("CanSuspend", "", "s", m_can, 0),
	SD_BUS_METHOD("CanHibernate", "", "s", m_can, 0),
	SD_BUS_METHOD("CanHybridSleep", "", "s", m_can, 0),
	SD_BUS_METHOD("CanSuspendThenHibernate", "", "s", m_can, 0),
	SD_BUS_SIGNAL("PrepareForSleep", "b", 0),
	SD_BUS_SIGNAL("PrepareForShutdown", "b", 0),
	SD_BUS_SIGNAL("SessionNew", "so", 0),
	SD_BUS_SIGNAL("SessionRemoved", "so", 0),
	SD_BUS_PROPERTY("IdleHint", "b", p_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("BlockInhibited", "s", p_str, (size_t)"", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("DelayInhibited", "s", p_str, (size_t)"", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("PreparingForSleep", "b", p_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("PreparingForShutdown", "b", p_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_VTABLE_END
};

static const sd_bus_vtable session_vt[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("TakeControl", "b", "", s_take_control, 0),
	SD_BUS_METHOD("ReleaseControl", "", "", m_nothing, 0),
	SD_BUS_METHOD("TakeDevice", "uu", "hb", s_take_device, 0),
	SD_BUS_METHOD("ReleaseDevice", "uu", "", m_nothing, 0),
	SD_BUS_METHOD("PauseDeviceComplete", "uu", "", m_nothing, 0),
	SD_BUS_METHOD("Activate", "", "", m_nothing, 0),
	SD_BUS_METHOD("Lock", "", "", m_nothing, 0),
	SD_BUS_METHOD("Unlock", "", "", m_nothing, 0),
	SD_BUS_METHOD("Terminate", "", "", m_nothing, 0),
	SD_BUS_METHOD("SetType", "s", "", s_set_type, 0),
	SD_BUS_METHOD("SetIdleHint", "b", "", s_set_idle, 0),
	SD_BUS_METHOD("SetLockedHint", "b", "", s_set_locked, 0),
	SD_BUS_METHOD("SetBrightness", "ssu", "", m_nothing, 0),
	SD_BUS_SIGNAL("PauseDevice", "uus", 0),
	SD_BUS_SIGNAL("ResumeDevice", "uuh", 0),
	SD_BUS_SIGNAL("Lock", "", 0),
	SD_BUS_SIGNAL("Unlock", "", 0),
	SD_BUS_PROPERTY("Id", "s", p_str, (size_t)"1", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("User", "(uo)", p_user, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Name", "s", p_str, (size_t)"root", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Seat", "(so)", p_seat, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("VTNr", "u", p_u, 1, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("TTY", "s", p_str, (size_t)"tty1", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Display", "s", p_str, (size_t)"", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Remote", "b", p_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Service", "s", p_str, (size_t)"nx2linux", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Desktop", "s", p_str, (size_t)"KDE", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Leader", "u", p_leader, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Type", "s", p_type, 0, 0),
	SD_BUS_PROPERTY("Class", "s", p_str, (size_t)"user", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Active", "b", p_true, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("State", "s", p_str, (size_t)"active", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("IdleHint", "b", p_flag, (size_t)&idle, 0),
	SD_BUS_PROPERTY("LockedHint", "b", p_flag, (size_t)&locked, 0),
	SD_BUS_PROPERTY("Timestamp", "t", p_t0, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_VTABLE_END
};

static const sd_bus_vtable seat_vt[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("SwitchTo", "u", "", m_nothing, 0),
	SD_BUS_METHOD("SwitchToNext", "", "", m_nothing, 0),
	SD_BUS_METHOD("SwitchToPrevious", "", "", m_nothing, 0),
	SD_BUS_METHOD("ActivateSession", "s", "", m_nothing, 0),
	SD_BUS_PROPERTY("Id", "s", p_str, (size_t)"seat0", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("ActiveSession", "(so)", p_session, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("CanTTY", "b", p_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("CanGraphical", "b", p_true, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Sessions", "a(so)", p_sessions, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("IdleHint", "b", p_false, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_VTABLE_END
};

static const sd_bus_vtable user_vt[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("UID", "u", p_u, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("GID", "u", p_u, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Name", "s", p_str, (size_t)"root", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("RuntimePath", "s", p_str, (size_t)"/run/user/0", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("State", "s", p_str, (size_t)"active", SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Display", "(so)", p_session, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Sessions", "a(so)", p_sessions, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_VTABLE_END
};

/* --ready-fd=N: once the name is owned, write "ready\n" to descriptor N and
 * close it. nx2-desktop.sh waits on a pipe for that line instead of asking
 * the bus again and again (every dbus-send is a fork and exec on NX2Linux). */
static int ready_fd_arg(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) {
		if (!strncmp(argv[i], "--ready-fd=", 11)) {
			char *end;
			long fd = strtol(argv[i] + 11, &end, 10);
			if (*end || fd < 0 || fd > 1023) {
				fprintf(stderr, "nx2-login1: bad %s\n", argv[i]);
				exit(2);
			}
			return (int)fd;
		}
		fprintf(stderr, "nx2-login1: unknown argument %s\n", argv[i]);
		exit(2);
	}
	return -1;
}

int main(int argc, char **argv)
{
	int ready_fd = ready_fd_arg(argc, argv);
	sd_bus *bus = NULL;
	int r = sd_bus_open_system(&bus);
	if (r < 0) {
		fprintf(stderr, "nx2-login1: system bus: %s\n", strerror(-r));
		return 1;
	}
	struct { const char *path, *iface; const sd_bus_vtable *vt; } objs[] = {
		{ "/org/freedesktop/login1", "org.freedesktop.login1.Manager", manager_vt },
		{ SESSION, "org.freedesktop.login1.Session", session_vt },
		{ "/org/freedesktop/login1/session/auto", "org.freedesktop.login1.Session", session_vt },
		{ "/org/freedesktop/login1/session/self", "org.freedesktop.login1.Session", session_vt },
		{ SEAT, "org.freedesktop.login1.Seat", seat_vt },
		{ "/org/freedesktop/login1/seat/self", "org.freedesktop.login1.Seat", seat_vt },
		{ USER, "org.freedesktop.login1.User", user_vt },
		{ "/org/freedesktop/login1/user/self", "org.freedesktop.login1.User", user_vt },
	};
	for (unsigned i = 0; i < sizeof(objs) / sizeof(objs[0]); i++) {
		/* user data NULL: a property's "offset" is then the pointer its getter gets */
		r = sd_bus_add_object_vtable(bus, NULL, objs[i].path, objs[i].iface, objs[i].vt, NULL);
		if (r < 0) {
			fprintf(stderr, "nx2-login1: %s: %s\n", objs[i].path, strerror(-r));
			return 1;
		}
	}
	r = sd_bus_request_name(bus, "org.freedesktop.login1", 0);
	if (r < 0) {
		fprintf(stderr, "nx2-login1: name: %s\n", strerror(-r));
		return 1;
	}
	fprintf(stderr, "nx2-login1: ready\n");
	if (ready_fd >= 0) {
		/* the reader may be gone already: a failed write must not kill us */
		signal(SIGPIPE, SIG_IGN);
		(void)!write(ready_fd, "ready\n", 6);
		close(ready_fd);
	}
	for (;;) {
		r = sd_bus_process(bus, NULL);
		if (r < 0) {
			fprintf(stderr, "nx2-login1: %s\n", strerror(-r));
			return 1;
		}
		if (r > 0)
			continue;
		r = sd_bus_wait(bus, (uint64_t)-1);
		if (r < 0 && r != -EINTR)
			return 1;
	}
}
