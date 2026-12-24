/* SPDX-License-Identifier: GPL-2.0-or-later
 * The Linux kernel of NX2Linux: LKL (upstream lkl/linux) started on nx2host. */
#ifndef NX2KERNEL_H
#define NX2KERNEL_H
#include <stddef.h>
#include <stdint.h>

int nx2k_start(uint64_t mem_bytes, const char *extra_cmdline);
void nx2k_stop(void);
/* the guest's network (kernel/net): virtio-net + NAT of host sockets, added
 * after boot; 0 or an NX2H_ error. Stopped by nx2k_stop. */
int nx2k_net_start(void);
void nx2k_net_stop(void);
int nx2k_net_up(void);
void nx2k_net_refresh_dns(void);
void nx2k_net_guest_config(void);   /* /etc/resolv.conf (after chroot) */
/* SNTP from the host side: sets the guest's wall clock; 0 on success */
int nx2k_time_sync(const char *server, int64_t *offset_ns);
/* Wall clock the kernel uses: host clock plus the offset found by time
 * synchronisation (the console's clock can be months off). */
int64_t nx2k_wall_ns(void);
void nx2k_set_wall_offset(int64_t ns);
/* The guest's CLOCK_MONOTONIC: the kernel's monotonic clock (counts from the
 * kernel's boot), computed from the host counter without a system call. */
uint64_t nx2k_mono_ns(void);
void nx2k_stats(uint32_t *kernel_threads, uint32_t *peak);
/* O(1) LKL host-task TLS switch for NX2Linux's M:N thread multiplexer. */
void *nx2k_get_task(void);
void nx2k_set_task(void *task);
/* Returns 1 when another thread is currently waiting on LKL's CPU lock. */
int nx2k_cpu_contended(void);
/* Mounts the root disk (the kernel's vda, from nx2_blk_add) as ext4; mnt
 * receives the mount point. Logs a diagnosis if that fails. */
long nx2k_mount_root(char *mnt, unsigned mnt_len);
/* NX2Linux's own guest files (kernel/overlay.c): written below root (the
 * mount point) when the disk's stamp differs; called by nx2k_mount_root */
long nx2k_overlay_apply(const char *root);
/* The root disk grows by itself while Linux runs (kernel/grow.c). prepare:
 * by nx2k_mount_root, before the overlay is written; grown_by_journal: must
 * the disk be mounted once more before that? start: in the guest's
 * root, after /dev is mounted and descriptors 0 to 2 are taken; stop: before
 * the guest's programs are waited for. */
int nx2k_disk_grown_by_journal(const char *dev);
void nx2k_disk_prepare(const char *root, const char *dev, int may_grow);
void nx2k_disk_grow_start(void);
void nx2k_disk_grow_stop(void);
/* A call ended with ENOSPC: waits until the disk has room for bytes more (0:
 * for anything). 2 it grew for that, 1 there is room, 0 there is none. */
int nx2k_disk_need(uint64_t bytes);
/* adds to the answer of statfs what the disk can still grow */
struct lkl_statfs;
void nx2k_disk_statfs(struct lkl_statfs *fs);
/* the Plus menu: its line, and what is said about it (more, may be NULL) */
void nx2k_disk_text(char *line, size_t n, char *more, size_t m);
int nx2k_disk_limit_next(void);   /* the user's next choice, kept in disk-limit.txt; GiB, 0 automatic, -1 off */
/* /dev/fd, /dev/std{in,out,err}, /dev/shm (in the guest's root, after /dev) */
void nx2k_dev_setup(void);

/* the buffer the guest's KMS device (nx2drm) shows: set by the kernel on
 * each plane update; vaddr NULL while no buffer is shown. seq counts updates. */
/* vaddr is the first visible pixel, shown at x,y with width x height pixels
 * (the primary plane may be smaller than the screen: black around it) */
struct nx2k_scanout { const void *vaddr; unsigned pitch, width, height, fourcc; int x, y; unsigned long seq;
	/* the cursor plane (ARGB8888), drawn by the host over the picture; NULL: none */
	const void *cur; unsigned cur_pitch, cur_w, cur_h; int cur_x, cur_y; };
/* Buffer addresses are valid only until nx2k_scanout_release(). */
void nx2k_scanout_acquire(struct nx2k_scanout *out);
void nx2k_scanout_release(void);
/* The real screen starts a new picture: nx2drm's vblank interrupt. Any
 * host thread, while the kernel runs. */
void nx2k_vblank(void);
#ifdef NX2_SIM
/* Called under the scanout lock for visible KMS commits. No blocking or
 * re-entry. Passing NULL waits for pending callbacks and detaches. */
void nx2k_observe_flips(void (*observer)(uint64_t ns));
#endif
#endif
