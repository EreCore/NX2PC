/* SPDX-License-Identifier: GPL-2.0-or-later
 * Mounting the root disk, shared by the console (host/horizon/main.c) and
 * the sandbox (rt/tests/nx2run.c) so both run the same path.
 *
 * The disk is mounted from the node that the kernel makes for it itself
 * (devtmpfs /dev/vda). LKL's own lkl_mount_dev() is not used: on the console
 * the kernel refused the node it makes ("Can't open blockdev", -ENXIO, 0.2.3
 * in Civ VII), and since the disk is a device of ours (vblk.c) it does not
 * find it at all (-ENOENT). If the mount fails, everything that tells whether
 * the block layer knows the disk and can read it goes to the log.
 */
#include <stdio.h>
#include <string.h>

#include <lkl.h>
#include <lkl_host.h>

#include "nx2diag.h"
#include "nx2host.h"
#include "nx2kernel.h"

static void log_file(const char *path)
{
	char buf[512];
	long fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
	if (fd < 0) {
		NX2_LOGW(BLK, 11030, "root disk: %s: open %ld", path, fd);
		return;
	}
	long n = lkl_sys_read((int)fd, buf, sizeof(buf) - 1);
	lkl_sys_close((int)fd);
	if (n < 0) {
		NX2_LOGW(BLK, 11030, "root disk: %s: read %ld", path, n);
		return;
	}
	buf[n] = 0;
	for (long i = 0; i < n; i++)
		if (buf[i] == '\n')
			buf[i] = ' ';
	NX2_LOGI(BLK, 11031, "root disk: %s: %s", path, buf);
}

/* Opens a block node and reads the ext4 superblock's magic (offset 0x438). */
static void probe_node(const char *node)
{
	long fd = lkl_sys_open(node, LKL_O_RDONLY, 0);
	if (fd < 0) {
		NX2_LOGW(BLK, 11032, "root disk: open %s: %ld", node, fd);
		return;
	}
	unsigned char sb[2048];
	long n = lkl_sys_read((int)fd, (char *)sb, sizeof(sb));
	lkl_sys_close((int)fd);
	NX2_LOGI(BLK, 11033, "root disk: read %s: %ld bytes, ext4 magic %02x%02x", node, n,
		 n >= 0x43a ? sb[0x439] : 0, n >= 0x43a ? sb[0x438] : 0);
}

static void diagnose(long error)
{
	NX2_LOGE(BLK, 11034, "root disk not mounted: %ld", error);
	if (lkl_mount_fs("proc") >= 0)
		log_file("/proc/partitions");
	if (lkl_mount_fs("sysfs") >= 0) {
		log_file("/sysfs/block/vda/dev");
		log_file("/sysfs/block/vda/size");
		log_file("/sysfs/block/vda/stat");
		log_file("/sysfs/block/vda/ro");
	}
	probe_node("/kdevtmpfs/vda");
}

#define VDA "/kdevtmpfs/vda"

/* Unmounts for good. For a thread of the kernel, as ours is one, umount only
 * leaves the rest to a work item; a mount right after it gets the same ext4
 * instance back. Nobody can open the device for himself alone before that is
 * gone. */
static long unmount_vda(void)
{
	long r = lkl_sys_umount("/mnt/vda", 0);
	for (int i = 0; r >= 0 && i < 1000; i++) {
		long fd = lkl_sys_open(VDA, LKL_O_RDONLY | LKL_O_EXCL | LKL_O_CLOEXEC, 0);
		if (fd >= 0)
			return lkl_sys_close((unsigned)fd);
		if (fd != -LKL_EBUSY)
			return fd;
		nx2h_sleep_ns(5000000);
	}
	return r < 0 ? r : -LKL_EBUSY;
}

long nx2k_mount_root(char *mnt, unsigned mnt_len)
{
	int may_grow = 1;
	long r = lkl_sys_mkdir("/kdevtmpfs", 0755);
	if (r >= 0 || r == -LKL_EEXIST)
		r = lkl_sys_mount("devtmpfs", "/kdevtmpfs", "devtmpfs", 0, NULL);
	if (r >= 0 || r == -LKL_EBUSY) {
		lkl_sys_mkdir("/mnt", 0700);
		lkl_sys_mkdir("/mnt/vda", 0700);
		r = lkl_sys_mount(VDA, "/mnt/vda", "ext4", 0, NULL);
		if (r >= 0 && nx2k_disk_grown_by_journal(VDA)) {
			long u = unmount_vda();
			long again = lkl_sys_mount(VDA, "/mnt/vda", "ext4", 0, NULL);
			if (again != -LKL_EBUSY)   /* EBUSY: it is still mounted there */
				r = again;
			may_grow = u >= 0;
			NX2_LOGI(BLK, 11038, "the last start ended while the disk grew: mounted again (%ld, %ld)", u, again);
		}
	}
	if (r < 0) {
		diagnose(r);
		return r;
	}
	snprintf(mnt, mnt_len, "/mnt/vda");
	NX2_LOGI(BLK, 11036, "root disk mounted from /dev/vda (devtmpfs)");
	nx2k_disk_prepare(mnt, VDA, may_grow);
	nx2k_overlay_apply(mnt);
	return 0;
}

/* What udev and systemd would add to devtmpfs' nodes: /dev/fd and the std
 * links (bash's process substitution <(...) opens /dev/fd/63, 0.4.1 had
 * none) and /dev/shm for POSIX shared memory (shm_open). Called in the guest's
 * root after /dev is mounted. */
void nx2k_dev_setup(void)
{
	lkl_sys_symlink("/proc/self/fd", "/dev/fd");
	lkl_sys_symlink("/proc/self/fd/0", "/dev/stdin");
	lkl_sys_symlink("/proc/self/fd/1", "/dev/stdout");
	lkl_sys_symlink("/proc/self/fd/2", "/dev/stderr");
	lkl_sys_mkdir("/dev/shm", 01777);
	long r = lkl_sys_mount("tmpfs", "/dev/shm", "tmpfs", LKL_MS_NOSUID | LKL_MS_NODEV, "mode=1777");
	if (r < 0 && r != -LKL_EBUSY)
		NX2_LOGW(BLK, 11037, "/dev/shm not mounted: %ld", r);
}
