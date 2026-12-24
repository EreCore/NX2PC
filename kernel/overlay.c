/* SPDX-License-Identifier: GPL-2.0-or-later
 * NX2Linux's own files in the guest system: rootfs-build/overlay and the
 * guest programs of gfx/guest (nx2-login1), packed by tools/make-overlay.py
 * into this program. After the root file system is mounted they are written
 * into it when the disk's stamp (/usr/lib/nx2linux/overlay.stamp) differs,
 * so a disk already on the card gets the files of a new version without
 * being replaced (8 GiB). Each file is written next to its place and renamed
 * over it; the stamp comes last, so an interrupted update is redone.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <lkl.h>

#include "nx2diag.h"
#include "nx2host.h"
#include "nx2kernel.h"

extern const unsigned char nx2_overlay_blob[], nx2_overlay_blob_end[];

#define STAMP "/usr/lib/nx2linux/overlay.stamp"

static uint32_t rd32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* every missing parent directory of path (root-relative path, absolute) */
static void parents(const char *path)
{
	char d[512];
	snprintf(d, sizeof(d), "%s", path);
	for (char *s = d + 1; *s; s++) {
		if (*s != '/')
			continue;
		*s = 0;
		lkl_sys_mkdir(d, 0755);
		*s = '/';
	}
}

static long write_file(const char *path, const unsigned char *data, uint32_t len, uint32_t mode)
{
	char tmp[540];
	snprintf(tmp, sizeof(tmp), "%s.nx2new", path);
	parents(path);
	long fd = lkl_sys_open(tmp, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC | LKL_O_CLOEXEC, mode & 07777);
	if (fd < 0)
		return fd;
	long r = 0;
	for (uint32_t done = 0; done < len && r >= 0;) {
		r = lkl_sys_write((int)fd, (const char *)data + done, len - done);
		if (r > 0)
			done += (uint32_t)r;
		else if (r == 0)
			r = -LKL_EIO;
	}
	if (r >= 0)
		r = lkl_sys_fchmod((int)fd, mode & 07777);
	if (r >= 0)
		r = lkl_sys_fsync((int)fd);
	long closed = lkl_sys_close((int)fd);
	if (r >= 0)
		r = closed;
	if (r >= 0)
		r = lkl_sys_rename(tmp, path);
	if (r < 0)
		lkl_sys_unlink(tmp);
	return r;
}

long nx2k_overlay_apply(const char *root)
{
	const unsigned char *b = nx2_overlay_blob, *end = nx2_overlay_blob_end;
	if (end - b < 28 || memcmp(b, "NX2OVL1", 8)) {
		NX2_LOGE(BOOT, 2410, "overlay: no valid blob in the program");
		return -1;
	}
	uint32_t count = rd32(b + 8);
	char version[17];
	memcpy(version, b + 12, 16);
	version[16] = 0;
	/* the paths below are inside the guest's root, which is not the
	 * process root yet (mounted at root, chroot comes later) */
	char path[512], have[32] = "";
	snprintf(path, sizeof(path), "%s%s", root, STAMP);
	long fd = lkl_sys_open(path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd >= 0) {
		long n = lkl_sys_read((int)fd, have, sizeof(have) - 1);
		have[n > 0 ? n : 0] = 0;
		have[strcspn(have, "\n")] = 0;
		lkl_sys_close((int)fd);
	}
	if (!strcmp(have, version)) {
		NX2_LOGI(BOOT, 2411, "overlay %s already on the disk (%u entries)", version, count);
		return 0;
	}
	uint64_t t0 = nx2h_monotonic_ns(), bytes = 0;
	int files = 0, dirs = 0, links = 0, errors = 0;
	const unsigned char *p = b + 28;
	uint32_t i;
	for (i = 0; i < count; i++) {
		if (end - p < 16)
			break;
		uint32_t type = p[0], mode = rd32(p + 4), plen = rd32(p + 8), dlen = rd32(p + 12);
		p += 16;
		if ((uint64_t)(end - p) < (uint64_t)plen + dlen || plen == 0 || plen > 400)
			break;
		snprintf(path, sizeof(path), "%s%.*s", root, (int)plen, (const char *)p);
		const unsigned char *data = p + plen;
		p += plen + dlen;
		long r;
		if (type == 1) {
			parents(path);
			r = lkl_sys_mkdir(path, mode & 07777);
			if (r == -LKL_EEXIST)
				r = 0;
			dirs++;
		} else if (type == 2) {
			r = write_file(path, data, dlen, mode);
			files++;
			bytes += dlen;
		} else if (type == 3) {
			char target[400];
			snprintf(target, sizeof(target), "%.*s", (int)dlen, (const char *)data);
			parents(path);
			lkl_sys_unlink(path);
			r = lkl_sys_symlink(target, path);
			links++;
		} else {
			r = -LKL_EINVAL;
		}
		if (r < 0) {
			errors++;
			NX2_LOGW(BOOT, 2412, "overlay: %s: error %ld", path + strlen(root), r);
		}
	}
	if (i != count || p != end) {
		NX2_LOGE(BOOT, 2410, "overlay %s: invalid entry table at %u/%u", version, i, count);
		errors++;
	}
	if (errors) {
		NX2_LOGE(BOOT, 2413, "overlay %s: %d errors, stamp not written (next start tries again)", version, errors);
		return -1;
	}
	snprintf(path, sizeof(path), "%s%s", root, STAMP);
	char line[20];
	snprintf(line, sizeof(line), "%s\n", version);
	lkl_sys_sync();
	long wrote = write_file(path, (const unsigned char *)line, (uint32_t)strlen(line), 0644);
	if (wrote < 0) {
		NX2_LOGE(BOOT, 2413, "overlay %s: could not write stamp (%ld)", version, wrote);
		return wrote;
	}
	lkl_sys_sync();
	NX2_LOGI(BOOT, 2414, "overlay %s written (was %s): %d files (%llu KiB), %d directories, %d links in %.0f ms",
		 version, have[0] ? have : "none", files, (unsigned long long)(bytes >> 10), dirs, links,
		 (nx2h_monotonic_ns() - t0) / 1e6);
	return 0;
}
