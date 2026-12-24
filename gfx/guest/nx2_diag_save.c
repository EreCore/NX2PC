/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2-diag-save - Save diagnostic/test reports directly to Switch 2 SD card
 * (sdmc:/NX2Diagnostics/NX2PC/<filename>) via NX2_SYS_DIAG_SAVE, and query
 * live hardware input status via NX2_SYS_INPUT_STATUS.
 *
 * Usage:
 *   nx2-diag-save <filename> [source_file]   (reads stdin if source_file omitted)
 *   nx2-diag-save --input-status             (prints live USB kbd/mouse/pad state)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../host/include/nx2hw.h"

#define MAX_REPORT_BYTES (512u * 1024u)

static int cmd_input_status(void)
{
	struct nx2_input_status st;
	memset(&st, 0, sizeof(st));
	if (syscall(NX2_SYS_INPUT_STATUS, &st) != 0) {
		fprintf(stderr, "nx2-diag-save: input status syscall failed\n");
		return 1;
	}
	printf("usb_kbd_present=%u\nusb_kbd_events=%u\nusb_mouse_present=%u\n"
	       "usb_mouse_events=%u\ncontrollers=%u\ntouch_events=%u\nusbhs_rc=%#x\nnote=%s\n",
	       st.usb_kbd_present, st.usb_kbd_events, st.usb_mouse_present,
	       st.usb_mouse_events, st.controllers, st.touch_events, st.usbhs_rc, st.note);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "--input-status"))
		return cmd_input_status();
	if (argc < 2) {
		fprintf(stderr, "usage: nx2-diag-save <filename> [source_file]\n"
				"       nx2-diag-save --input-status\n");
		return 2;
	}
	const char *name = argv[1];
	const char *src = (argc >= 3) ? argv[2] : NULL;
	/* Accept both `<filename> [source_file]` and `<source_path> <filename>`. */
	if (src && strchr(name, '/') && !strchr(src, '/')) {
		const char *tmp = name;
		name = src;
		src = tmp;
	}
	int fd = STDIN_FILENO;
	if (src && strcmp(src, "-") != 0) {
		fd = open(src, O_RDONLY);
		if (fd < 0) {
			perror(src);
			return 1;
		}
	}
	char *buf = malloc(MAX_REPORT_BYTES);
	if (!buf) {
		if (fd != STDIN_FILENO) close(fd);
		return 1;
	}
	size_t len = 0;
	while (len < MAX_REPORT_BYTES) {
		ssize_t n = read(fd, buf + len, MAX_REPORT_BYTES - len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		len += (size_t)n;
	}
	if (fd != STDIN_FILENO)
		close(fd);

	long r = syscall(NX2_SYS_DIAG_SAVE, name, buf, len);
	free(buf);
	if (r < 0) {
		fprintf(stderr, "nx2-diag-save: failed to save %s (%ld)\n", name, r);
		return 1;
	}
	printf("sdmc:/NX2Diagnostics/NX2PC/%s (%ld bytes)\n", name, r);
	return 0;
}
