/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2BLK_H
#define NX2BLK_H
#include <stdint.h>
#include <sys/uio.h>
#include <lkl.h>
#include <lkl_host.h>

struct nx2_blk;
struct nx2_blk_stats {
	uint64_t reads, writes, flushes, rbytes, wbytes, errors, service_ns, delay_ns;
	uint64_t hits, misses, card_reads, card_bytes, cache_size, card_requests;
};
/* base: path without the ".NNN" suffix of the segment files */
struct nx2_blk *nx2_blk_open(const char *base, int readonly);
const char *nx2_blk_problem(void);            /* why it did not open, for the user ("": no disk) */
int nx2_blk_add(struct nx2_blk *b);           /* LKL disk id, call before nx2k_start */
void nx2_blk_report(struct nx2_blk *b);
void nx2_blk_close(struct nx2_blk *b);
void nx2_blk_stats(struct nx2_blk *b, struct nx2_blk_stats *s);
/* Snapshot stats of the active primary root block device (0 if active, -1 if none). */
int nx2_blk_global_stats(struct nx2_blk_stats *s);
/* 1: the whole read came from the cache, without waiting for anything */
int nx2_blk_read_cached(struct nx2_blk *b, uint64_t sector, const struct iovec *v, int n);

/* The disk nx2_blk_add gave to the kernel, or NULL */
struct nx2_blk *nx2_blk_primary(void);
/* Bytes: of a segment, of all of them, of the ext4 on them when the disk was
 * opened (0: none), and what the disk can have at most */
struct nx2_blk_shape { uint64_t segment, capacity, fs, most; };
void nx2_blk_shape(struct nx2_blk *b, struct nx2_blk_shape *s);
/* The size of the file system from its superblock (1 KiB), 0: not ext4 */
uint64_t nx2_ext4_bytes(const unsigned char *superblock);
/* One more segment file at the end of a disk in use; the kernel does not know
 * of it yet (nx2_vblk_resized). 0 or -errno, then the disk is as before.
 * Ends early when *stop is set. One caller at a time. */
int nx2_blk_extend(struct nx2_blk *b, const volatile int *stop);

/* The virtio device in front of it, with its own thread (vblk.c). The
 * handle of the disk is a struct nx2_blk. */
int nx2_vblk_add(struct lkl_disk disk);       /* 0: the kernel's first disk; before its start */
void nx2_vblk_resized(uint64_t bytes);        /* tells the running kernel the new size */
void nx2_vblk_stop(void);                     /* after its stop */
#endif
