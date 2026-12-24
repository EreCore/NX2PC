/* SPDX-License-Identifier: GPL-2.0-or-later
 * The Linux disk grows while Linux runs.
 *
 * FAT32 has no sparse files, so a large disk would take all of its size from
 * the card on the first day. It starts with 8 GiB instead. When less than a
 * segment (1 GiB) is left free in it, a thread puts the next segment file on
 * the card (blk.c), tells the kernel the new size (vblk.c) and has ext4 take
 * it in, as resize2fs does with a mounted file system. A program that was
 * faster than that waits in its system call (nx2k_disk_need, dispatch.c).
 *
 * Why Linux is not simply given a huge disk whose segments appear when it
 * writes to them: the card's free space belongs to the games as well. Once
 * they have taken what was promised, a write in the middle of the file
 * system fails, long after the program was told that its data is saved, and
 * ext4 loses it and goes read-only. This way ext4 knows only of space that
 * exists, and a full card is an ordinary "No space left on device".
 *
 * A disk never becomes smaller again: ext4 cannot do that while mounted.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lkl.h>
#include <lkl_host.h>

#include "nx2blk.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "nx2kernel.h"
#include "grow_policy.h"
#include "../rt/sync/sync.h"

#define EXT4_MAGIC 0xef53
#define EXT4_IOC_RESIZE_FS 0x40086610   /* _IOW('f', 16, __u64) */
#define BLKGETSIZE64 0x80081272         /* _IOR(0x12, 114, size_t) */

#define SECOND 1000000000ULL
#define FILES_LOW 16384                 /* free inodes; a package can bring thousands of files */
#define STACK (256 * 1024)              /* the kernel's code runs on it */

static struct {
	struct nx2_blk *b;
	char root[64];
	const char *dev;
	struct nx2_mutex lock;          /* the values below; never held while waiting for the card */
	struct nx2_grow_in in;
	uint64_t free, files;           /* bytes and files free for programs */
	uint64_t measured, took;        /* when the card was measured, and how long that took */
	__lkl__kernel_fsid_t id;
	uint64_t need;                  /* the largest wish of those who wait */
	int failed;
	volatile uint32_t asked, answered;
	volatile int stop;
	int running;
	nx2h_thread_t thread;
} G;

static const int limits[] = { 0, 16, 32, 64, 128, -1 };   /* GiB; see limit_gb */
#define LIMITS ((int)(sizeof(limits) / sizeof(limits[0])))

static void limit_path(char *p, size_t n) { snprintf(p, n, "%s/disk-limit.txt", nx2h_app_dir()); }

static int limit_load(void)
{
	char p[576], s[16] = "";
	limit_path(p, sizeof(p));
	FILE *f = fopen(p, "r");
	if (!f)
		return 0;
	if (!fgets(s, sizeof(s), f))
		s[0] = 0;
	fclose(f);
	int n = atoi(s);
	return !strncmp(s, "off", 3) ? -1 : n >= 1 && n <= 1024 ? n : 0;
}

static int limit_save(int n)
{
	char p[576];
	limit_path(p, sizeof(p));
	FILE *f = fopen(p, "w");
	if (!f)
		return -1;
	int bad = (n > 0 ? fprintf(f, "%d\n", n) : fprintf(f, "%s\n", n ? "off" : "auto")) < 0;
	return fclose(f) || bad ? -1 : 0;
}

/* Free space and files of the file system. */
static int look(struct lkl_statfs *fs)
{
	if (lkl_sys_statfs(G.root, fs) || fs->f_type != EXT4_MAGIC || !fs->f_bsize)
		return -1;
	nx2_mutex_lock(&G.lock);
	G.free = (uint64_t)fs->f_bavail * (uint64_t)fs->f_bsize;
	G.files = (uint64_t)fs->f_ffree;
	G.id = fs->f_fsid;
	nx2_mutex_unlock(&G.lock);
	return 0;
}

static void measure(void)
{
	uint64_t total = 0, avail = 0, t0 = nx2h_monotonic_ns();
	if (nx2h_card_space(&total, &avail))
		total = avail = 0;
	nx2_mutex_lock(&G.lock);
	G.in.card = total;
	G.in.card_free = avail;
	G.measured = nx2h_monotonic_ns();
	G.took = G.measured - t0;
	nx2_mutex_unlock(&G.lock);
}

/* May the card be measured again, so many seconds after the last time? It
 * serves nobody else while the system counts, and nobody knows how long that
 * takes on every card: if it is slow, the seconds become more. */
static int measure_after(uint64_t seconds)
{
	uint64_t slow = G.took / 30000000 + 1;   /* counted in 30 ms */
	return nx2h_monotonic_ns() - G.measured > seconds * slow * SECOND;
}

static struct nx2_grow_in now_in(void)
{
	nx2_mutex_lock(&G.lock);
	struct nx2_grow_in in = G.in;
	nx2_mutex_unlock(&G.lock);
	return in;
}

/* The size of the file system as the kernel has it: it reads the disk itself,
 * so this is true also after a journal was replayed. */
static uint64_t fs_size(const char *dev)
{
	unsigned char sb[1024];
	uint64_t n = 0;
	long fd = lkl_sys_open(dev, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	if (lkl_sys_pread64((unsigned)fd, (char *)sb, sizeof(sb), 1024) == (long)sizeof(sb))
		n = nx2_ext4_bytes(sb);
	lkl_sys_close((unsigned)fd);
	return n;
}

/* The driver takes the new size over in its own time, usually at once. */
static int kernel_sees(uint64_t bytes)
{
	for (int i = 0; i < 1000; i++) {
		unsigned long long n = 0;
		long fd = lkl_sys_open(G.dev, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
		if (fd >= 0) {
			lkl_sys_ioctl((unsigned)fd, BLKGETSIZE64, (long)&n);
			lkl_sys_close((unsigned)fd);
		}
		if (n >= bytes)
			return 1;
		nx2h_sleep_ns(5000000);
	}
	return 0;
}

static int fail(const char *what, long error)
{
	NX2_LOGE(BLK, 11053, "the disk does not grow any more until the next start: %s (%ld)", what, error);
	nx2_mutex_lock(&G.lock);
	G.failed = 1;
	nx2_mutex_unlock(&G.lock);
	return -1;
}

/* One segment more: 1 done, 0 not possible now, -1 failed. */
static int step(uint64_t block)
{
	measure();   /* the card may have become fuller since the last time */
	struct nx2_grow_in in = now_in();
	if (!nx2_disk_growth(&in))
		return 0;
	uint64_t to = (in.fs / in.segment + 1) * in.segment, t0 = nx2h_monotonic_ns();
	int added = to > in.capacity;
	if (added) {
		int rc = nx2_blk_extend(G.b, &G.stop);
		if (rc == -ECANCELED)
			return 0;
		if (rc)
			return fail("a new segment on the card", rc);
		/* what statfs adds up must not count the segment twice, not even
		 * for the moment until the card is measured again */
		in.capacity += in.segment;
		nx2_mutex_lock(&G.lock);
		G.in.capacity = in.capacity;
		G.in.card_free -= in.segment < G.in.card_free ? in.segment : G.in.card_free;
		nx2_mutex_unlock(&G.lock);
		nx2_vblk_resized(in.capacity);
	}
	uint64_t t1 = nx2h_monotonic_ns();
	if (!kernel_sees(to))
		return fail("the kernel does not see the new segment", 0);
	nx2_mutex_lock(&G.lock);
	G.in.fs = to;   /* before ext4 has it: rather too little than too much */
	nx2_mutex_unlock(&G.lock);
	unsigned long long blocks = to / block;
	long fd = lkl_sys_open(G.root, LKL_O_RDONLY | LKL_O_DIRECTORY | LKL_O_CLOEXEC, 0);
	long r = fd < 0 ? fd : lkl_sys_ioctl((unsigned)fd, EXT4_IOC_RESIZE_FS, (long)&blocks);
	if (fd >= 0)
		lkl_sys_close((unsigned)fd);
	if (r < 0) {
		nx2_mutex_lock(&G.lock);
		G.in.fs = in.fs;
		nx2_mutex_unlock(&G.lock);
		return fail(r == -LKL_EPERM ? "ext4 has found errors in this disk before, e2fsck on a computer repairs them"
					    : "ext4 did not take the new segment", r);
	}
	measure();
	in = now_in();
	NX2_LOGI(BLK, 11051, "disk grew to %llu MiB in %llu ms (%s %llu ms, ext4 %llu ms); card: %llu MiB free",
		 (unsigned long long)(to >> 20), (unsigned long long)((nx2h_monotonic_ns() - t0) / 1000000),
		 added ? "new segment" : "segment was there", (unsigned long long)((t1 - t0) / 1000000),
		 (unsigned long long)((nx2h_monotonic_ns() - t1) / 1000000), (unsigned long long)(in.card_free >> 20));
	return 1;
}

/* Can there be so much room at all? (lock held) */
static int possible(uint64_t bytes) { return bytes <= G.free + nx2_disk_usable(nx2_disk_growth(&G.in)); }

static int short_of(const struct lkl_statfs *fs, uint64_t need)
{
	uint64_t low = now_in().segment;
	return (uint64_t)fs->f_bavail * (uint64_t)fs->f_bsize < low + need + need / 64 || fs->f_ffree < FILES_LOW;
}

static void run(void *arg)
{
	(void)arg;
	struct lkl_statfs fs;
	int told = 0;
	measure();
	struct nx2_grow_in in = now_in();
	NX2_LOGI(BLK, 11050, "disk: %llu MiB, can grow by %llu MiB; card: %llu of %llu MiB free (%llu ms), %llu always stay so; limit %d",
		 (unsigned long long)(in.fs >> 20), (unsigned long long)(nx2_disk_growth(&in) >> 20),
		 (unsigned long long)(in.card_free >> 20), (unsigned long long)(in.card >> 20),
		 (unsigned long long)(G.took / 1000000), (unsigned long long)(nx2_card_reserve(in.card) >> 20), in.limit_gb);
	while (!__atomic_load_n(&G.stop, __ATOMIC_ACQUIRE)) {
		uint32_t asked = __atomic_load_n(&G.asked, __ATOMIC_ACQUIRE);
		nx2_mutex_lock(&G.lock);
		uint64_t need = G.need;
		int waiting = asked != G.answered, failed = G.failed;
		G.need = 0;
		nx2_mutex_unlock(&G.lock);
		int known = !look(&fs);
		if (measure_after(waiting ? 2 : 60))
			measure();
		nx2_mutex_lock(&G.lock);
		if (!possible(need))   /* the card has become fuller since the wish */
			need = 0;
		nx2_mutex_unlock(&G.lock);
		while (known && !failed && !G.stop && short_of(&fs, need)) {
			in = now_in();
			if (!nx2_disk_growth(&in)) {
				if (!told)
					NX2_LOGW(BLK, 11052, "disk: %llu MiB free and it cannot grow; card: %llu MiB free, limit %d",
						 (unsigned long long)(G.free >> 20), (unsigned long long)(in.card_free >> 20),
						 in.limit_gb);
				told = 1;
				if (measure_after(10))
					measure();   /* something may have been deleted */
				break;
			}
			told = 0;
			if (step((uint64_t)fs.f_bsize) <= 0)
				break;
			known = !look(&fs);
		}
		__atomic_store_n(&G.answered, asked, __ATOMIC_RELEASE);
		nx2h_wake_address(&G.answered, INT32_MAX);
		nx2h_wait_on_address(&G.asked, asked, (int64_t)SECOND);
	}
}

/* Waits until the thread has seen this wish: 1 it grew meanwhile, 0 not, -1
 * it is ending or stuck. */
static int ask(uint64_t bytes)
{
	nx2_mutex_lock(&G.lock);
	if (bytes > G.need)
		G.need = bytes;
	uint32_t mine = __atomic_add_fetch(&G.asked, 1, __ATOMIC_ACQ_REL);
	uint64_t size = G.in.fs, first = size;
	nx2_mutex_unlock(&G.lock);
	nx2h_wake_address(&G.asked, 1);
	uint64_t since = nx2h_monotonic_ns();
	for (uint32_t got; (int32_t)((got = __atomic_load_n(&G.answered, __ATOMIC_ACQUIRE)) - mine) < 0;) {
		uint64_t now = nx2h_monotonic_ns(), fs = now_in().fs;
		if (fs != size) {   /* it goes on: tens of GiB take their time */
			size = fs;
			since = now;
		}
		if (G.stop || nx2h_fatal_requested() || now - since > 60 * SECOND)
			return -1;
		nx2h_wait_on_address(&G.answered, got, (int64_t)SECOND);
	}
	return now_in().fs != first;
}

int nx2k_disk_need(uint64_t bytes)
{
	if (!G.running || G.stop)
		return 0;
	/* More than there can be is no reason to grow, that cannot be undone.
	 * But the card is measured only now and then: look again before no. */
	nx2_mutex_lock(&G.lock);
	int can = possible(bytes);
	nx2_mutex_unlock(&G.lock);
	int grew = ask(can ? bytes : 0);
	nx2_mutex_lock(&G.lock);
	int now = possible(bytes);
	nx2_mutex_unlock(&G.lock);
	if (!can && now && grew >= 0)
		grew = ask(bytes);
	if (grew < 0)
		return 0;
	nx2_mutex_lock(&G.lock);
	int enough = G.free >= (bytes ? bytes : 1U << 20) && G.files;
	nx2_mutex_unlock(&G.lock);
	return enough || (grew && !bytes) ? 1 + grew : 0;
}

void nx2k_disk_statfs(struct lkl_statfs *fs)
{
	if (!G.running || fs->f_type != EXT4_MAGIC || !fs->f_bsize)
		return;
	nx2_mutex_lock(&G.lock);
	uint64_t more = G.failed || memcmp(&fs->f_fsid, &G.id, sizeof(G.id)) ? 0 : nx2_disk_growth(&G.in);
	nx2_mutex_unlock(&G.lock);
	uint64_t block = (uint64_t)fs->f_bsize;
	fs->f_blocks += (more - more / 64) / block;
	fs->f_bfree += (more - more / 64) / block;
	fs->f_bavail += nx2_disk_usable(more) / block;
	fs->f_files += more >> 14;   /* a file for every 16 KiB, as mke2fs does */
	fs->f_ffree += more >> 14;
}

static unsigned gb(uint64_t bytes) { return (unsigned)((bytes + NX2_GIB / 2) / NX2_GIB); }

void nx2k_disk_text(char *line, size_t n, char *more, size_t m)
{
	if (!G.b) {
		snprintf(line, n, "Linux storage");
		if (more)
			more[0] = 0;
		return;
	}
	nx2_mutex_lock(&G.lock);
	struct nx2_grow_in in = G.in;
	uint64_t left = G.free, grow = nx2_disk_growth(&in);
	int failed = G.failed;
	nx2_mutex_unlock(&G.lock);
	char how[80];
	if (failed)
		snprintf(how, sizeof(how), "could not grow (see log)");
	else if (in.limit_gb < 0)
		snprintf(how, sizeof(how), "does not grow (your choice)");
	else if (grow)
		snprintf(how, sizeof(how), "grows when needed, up to %u GB%s", gb(in.fs + grow), in.limit_gb ? " (your limit)" : "");
	else if (in.limit_gb && in.fs >= (uint64_t)in.limit_gb * NX2_GIB)
		snprintf(how, sizeof(how), "your limit of %d GB is reached", in.limit_gb);
	else if (in.fs >= in.most)
		snprintf(how, sizeof(how), "full size reached");
	else
		snprintf(how, sizeof(how), in.card ? "the SD card is too full to grow" : "checking the SD card");
	snprintf(line, n, "Linux storage: %u GB, %s", gb(in.fs), how);
	if (!more)
		return;
	int k = snprintf(more, m, "%llu.%llu GB are free in Linux now. ", (unsigned long long)(left >> 30),
			 (unsigned long long)(((left & (NX2_GIB - 1)) * 10) >> 30));
	if (in.limit_gb >= 0 && !failed && k > 0 && (size_t)k < m)
		k += snprintf(more + k, m - (size_t)k, "It grows by 1 GB when that falls below 1 GB. ");
	if (in.card && k > 0 && (size_t)k < m)
		snprintf(more + k, m - (size_t)k, "%u GB of the SD card always stay free (%u GB are free now).",
			 gb(nx2_card_reserve(in.card)), gb(in.card_free));
}

/* The next limit that makes a difference: automatic, 16 ... 128 GB, off. */
int nx2k_disk_limit_next(void)
{
	if (!G.b)
		return -1;
	struct nx2_grow_in in = now_in();
	int at = 0;
	while (at < LIMITS && limits[at] != in.limit_gb)
		at++;
	do
		at = (at + 1) % LIMITS;
	while (limits[at] > 0 && (uint64_t)limits[at] * NX2_GIB <= in.fs);
	if (limit_save(limits[at]))
		NX2_LOGW(BLK, 11054, "the limit of the disk could not be saved");
	nx2_mutex_lock(&G.lock);
	G.in.limit_gb = limits[at];
	nx2_mutex_unlock(&G.lock);
	NX2_LOGI(BLK, 11055, "limit of the disk: %d (0 automatic, -1 does not grow)", limits[at]);
	return limits[at];
}

/* A program that ended while the disk grew can have left the new size in the
 * journal and the old one in the superblock. The kernel counts the block
 * groups when it mounts a disk, before it replays the journal, and not again:
 * it then goes on with the old number, and stops with a BUG as soon as the
 * disk is to grow once more. Mounted a second time, it counts right. */
int nx2k_disk_grown_by_journal(const char *dev)
{
	struct nx2_blk *b = nx2_blk_primary();
	struct nx2_blk_shape s = { 0 };
	if (b)
		nx2_blk_shape(b, &s);
	return s.fs && fs_size(dev) > s.fs;
}

/* Right after the mount, before this program writes its own files: a disk
 * that is full to the brim must take those as well. */
void nx2k_disk_prepare(const char *root, const char *dev, int may_grow)
{
	struct nx2_blk *b = nx2_blk_primary();
	struct lkl_statfs fs;
	struct nx2_blk_shape s;
	if (!b || G.running)
		return;
	memset(&G, 0, sizeof(G));
	nx2_mutex_init(&G.lock, 0);
	snprintf(G.root, sizeof(G.root), "%s", root);
	G.dev = dev;
	nx2_blk_shape(b, &s);
	G.b = b;
	G.in = (struct nx2_grow_in){ .segment = s.segment, .capacity = s.capacity, .most = s.most, .fs = fs_size(dev),
				     .limit_gb = limit_load() };
	if (!G.in.fs)
		G.in.fs = s.fs;
	if (!may_grow)
		fail("its block groups are not known for sure", 0);
	if (look(&fs) || G.failed || G.free >= s.segment / 4)
		return;
	NX2_LOGI(BLK, 11056, "disk: only %llu MiB free at the start", (unsigned long long)(G.free >> 20));
	step((uint64_t)fs.f_bsize);
}

/* In the guest's root, once descriptors 0 to 2 are taken. */
void nx2k_disk_grow_start(void)
{
	if (!G.b || G.running)
		return;
	snprintf(G.root, sizeof(G.root), "/");
	G.dev = "/dev/vda";
	G.running = !nx2h_thread_create(&G.thread, run, NULL, NULL, STACK, -1);
	if (!G.running)
		NX2_LOGW(BLK, 11057, "no thread for the disk's growth: it keeps its size");
}

/* Before the guest's programs are waited for: one of them may wait here. */
void nx2k_disk_grow_stop(void)
{
	if (!G.running)
		return;
	__atomic_store_n(&G.stop, 1, __ATOMIC_RELEASE);
	nx2h_wake_address(&G.asked, INT32_MAX);
	nx2h_wake_address(&G.answered, INT32_MAX);
	nx2h_thread_join(G.thread);
	G.running = 0;
}
