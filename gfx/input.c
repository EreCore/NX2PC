/* SPDX-License-Identifier: GPL-2.0-or-later
 * Input for graphical guest programs: a keyboard and an absolute pointer
 * the host creates through the guest kernel's uinput (/dev/input/event*).
 * Qt's evdev plugins (linuxfb), later KWin/libinput, read them like real
 * devices. Keys arrive as USB HID usages (libnx, keys.h) and are turned into
 * Linux key codes here.
 */
#include <stdio.h>
#include <string.h>
#include <lkl.h>

#include "gfx.h"
#include "nx2diag.h"
#include "nx2host.h"

#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2
#define EV_ABS 3
#define SYN_REPORT 0
#define REL_WHEEL 8
#define ABS_X 0
#define ABS_Y 1
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
#define BTN_TOUCH 0x14a

#define UI_DEV_CREATE 0x5501
#define UI_DEV_DESTROY 0x5502
#define UI_DEV_SETUP 0x405c5503
#define UI_ABS_SETUP 0x401c5504
#define UI_SET_EVBIT 0x40045564
#define UI_SET_KEYBIT 0x40045565
#define UI_SET_RELBIT 0x40045566
#define UI_SET_ABSBIT 0x40045567

struct k_input_id { uint16_t bustype, vendor, product, version; };
struct k_uinput_setup { struct k_input_id id; char name[80]; uint32_t ff_effects_max; };
struct k_absinfo { int32_t value, minimum, maximum, fuzz, flat, resolution; };
struct k_uinput_abs_setup { uint16_t code; uint16_t pad; struct k_absinfo absinfo; };
struct k_input_event { int64_t sec, usec; uint16_t type, code; int32_t value; };

static int kbd = -1, ptr = -1;
static char kbd_node[64], ptr_node[64];

/* USB HID usage (0x04..0xe7) -> Linux key code (drivers/hid/hid-input.c's table) */
static const uint8_t hid2linux[256] = {
	0, 0, 0, 0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21,
	44, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 28, 1, 14, 15, 57, 12, 13, 26, 27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59,
	60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88, 99, 70, 119, 110, 102, 104, 111, 107, 109, 106, 105, 108, 103,
	69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71, 72, 73, 82, 83, 86, 127, 116, 117, 183, 184, 185, 186,
	187, 188, 189, 190, 191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113, 115,
	114, 0, 0, 0, 121, 0, 89, 93, 124, 92, 94, 95, 0, 0, 0, 122, 123, 90, 91, 85, 0, 0, 0, 0, 0, 0, 0, 111, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 29, 42, 56, 125, 97, 54, 100, 126,
};

int nx2_hid_to_linux(int usage) { return usage >= 0 && usage < 256 ? hid2linux[usage] : 0; }

static int emit(int fd, int type, int code, int value)
{
	if (fd < 0)
		return -1;
	struct k_input_event e = { 0, 0, (uint16_t)type, (uint16_t)code, value };
	long r;
	do {
		r = lkl_sys_write(fd, (const char *)&e, sizeof(e));
	} while (r == -LKL_EINTR);
	return r == sizeof(e) ? 0 : -1;
}

/* /dev/input/eventN of the device called name: /sys/class/input/event*\/device/name */
static void find_node(const char *name, char *node, size_t nsize)
{
	int d = (int)lkl_sys_open("/sys/class/input", LKL_O_RDONLY | LKL_O_DIRECTORY | LKL_O_CLOEXEC, 0);
	if (d < 0)
		return;
	char ents[4096];
	long n;
	while (!node[0] && (n = lkl_sys_getdents64(d, (void *)ents, sizeof(ents))) > 0)
		for (long off = 0; off < n;) {
			struct { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[]; } *de = (void *)(ents + off);
			off += de->reclen;
			if (strncmp(de->name, "event", 5))
				continue;
			char path[128], got[96] = "";
			snprintf(path, sizeof(path), "/sys/class/input/%s/device/name", de->name);
			int f = (int)lkl_sys_open(path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
			long k = f >= 0 ? lkl_sys_read(f, got, sizeof(got) - 1) : -1;
			if (f >= 0)
				lkl_sys_close(f);
			if (k <= 0)
				continue;
			got[k] = 0;
			got[strcspn(got, "\n")] = 0;
			if (!strcmp(got, name)) {
				snprintf(node, nsize, "/dev/input/%s", de->name);
				break;
			}
		}
	lkl_sys_close(d);
}

static int make(const char *name, int pointer, char *node, size_t nsize)
{
	int fd = (int)lkl_sys_open("/dev/uinput", LKL_O_WRONLY | LKL_O_NONBLOCK | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	lkl_sys_ioctl(fd, UI_SET_EVBIT, EV_KEY);
	if (pointer) {
		lkl_sys_ioctl(fd, UI_SET_EVBIT, EV_ABS);
		lkl_sys_ioctl(fd, UI_SET_EVBIT, EV_REL);
		lkl_sys_ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
		lkl_sys_ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
		lkl_sys_ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE);
		lkl_sys_ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
		lkl_sys_ioctl(fd, UI_SET_ABSBIT, ABS_X);
		lkl_sys_ioctl(fd, UI_SET_ABSBIT, ABS_Y);
		struct k_uinput_abs_setup ax = { ABS_X, 0, { 0, 0, NX2_GFX_W - 1, 0, 0, 0 } };
		struct k_uinput_abs_setup ay = { ABS_Y, 0, { 0, 0, NX2_GFX_H - 1, 0, 0, 0 } };
		lkl_sys_ioctl(fd, UI_ABS_SETUP, (long)&ax);
		lkl_sys_ioctl(fd, UI_ABS_SETUP, (long)&ay);
	} else {
		for (int k = 1; k < 249; k++)
			lkl_sys_ioctl(fd, UI_SET_KEYBIT, k);
	}
	struct k_uinput_setup su;
	memset(&su, 0, sizeof(su));
	su.id.bustype = 0x06;   /* BUS_VIRTUAL */
	su.id.vendor = 0x057e;  /* Nintendo */
	su.id.product = pointer ? 0x2002 : 0x2001;
	snprintf(su.name, sizeof(su.name), "%s", name);
	long r = lkl_sys_ioctl(fd, UI_DEV_SETUP, (long)&su);
	if (!r)
		r = lkl_sys_ioctl(fd, UI_DEV_CREATE, 0);
	if (r) {
		lkl_sys_close(fd);
		NX2_LOGW(INPUT, 16001, "uinput %s: %ld", name, r);
		return (int)r;
	}
	find_node(name, node, nsize);
	NX2_LOGI(INPUT, 16000, "input device \"%s\": %s", name, node[0] ? node : "?");
	return fd;
}

int nx2_input_open(void)
{
	if (kbd < 0)
		kbd = make("NX2Linux Keyboard", 0, kbd_node, sizeof(kbd_node));
	if (ptr < 0)
		ptr = make("NX2Linux Pointer", 1, ptr_node, sizeof(ptr_node));
	return kbd >= 0 && ptr >= 0 ? 0 : -1;
}

const char *nx2_input_keyboard_node(void) { return kbd_node; }
const char *nx2_input_pointer_node(void) { return ptr_node; }

void nx2_input_key(int linux_code, int down)
{
	if (linux_code <= 0)
		return;
	if (linux_code == 87 && down) {   /* F11, before the client can resize */
		struct nx2h_stats st;
		nx2h_stats(&st);
		NX2_OP(GFX, 16218, "F11 free_mib=%llu maps=%llu enomem=%llu",
		       (unsigned long long)(st.mem_free >> 20), (unsigned long long)st.data_maps,
		       (unsigned long long)st.failures_enomem);
	}
	emit(kbd, EV_KEY, linux_code, down ? 1 : 0);
	emit(kbd, EV_SYN, SYN_REPORT, 0);
}

void nx2_input_pointer(int x, int y)
{
	emit(ptr, EV_ABS, ABS_X, x < 0 ? 0 : x >= NX2_GFX_W ? NX2_GFX_W - 1 : x);
	emit(ptr, EV_ABS, ABS_Y, y < 0 ? 0 : y >= NX2_GFX_H ? NX2_GFX_H - 1 : y);
	emit(ptr, EV_SYN, SYN_REPORT, 0);
}

int nx2_input_button(int which, int down)
{
	if (emit(ptr, EV_KEY, which == 1 ? BTN_RIGHT : which == 2 ? BTN_MIDDLE : BTN_LEFT, !!down))
		return -1;
	return emit(ptr, EV_SYN, SYN_REPORT, 0);
}

void nx2_input_wheel(int steps)
{
	emit(ptr, EV_REL, REL_WHEEL, steps);
	emit(ptr, EV_SYN, SYN_REPORT, 0);
}

void nx2_input_close(void)
{
	if (kbd >= 0) {
		lkl_sys_ioctl(kbd, UI_DEV_DESTROY, 0);
		lkl_sys_close(kbd);
	}
	if (ptr >= 0) {
		lkl_sys_ioctl(ptr, UI_DEV_DESTROY, 0);
		lkl_sys_close(ptr);
	}
	kbd = ptr = -1;
}
