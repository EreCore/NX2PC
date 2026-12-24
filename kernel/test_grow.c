/* SPDX-License-Identifier: GPL-2.0-or-later
 * The disk that grows (grow.c, blk.c), without a guest system.
 *   test_grow policy                    how far it may grow
 *   test_grow parts <dir>               segments: added, missing, too short, more than are open at once
 *   test_grow fill <MiB> <MiB largest>  a real ext4 in NX2SIM_SD (test_grow.sh): written to until it is full
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <lkl.h>
#include <lkl_host.h>
#include "grow_policy.h"
#include "nx2blk.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "nx2kernel.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define MIB (1ULL << 20)

static int policy(void)
{
	/* 64, 128 and 512 GB as cards really have them */
	CHECK(nx2_card_reserve(32 * NX2_GIB) == 2 * NX2_GIB);
	CHECK(nx2_card_reserve(120 * NX2_GIB) == 6 * NX2_GIB);
	CHECK(nx2_card_reserve(477 * NX2_GIB) == 8 * NX2_GIB);
	struct nx2_grow_in g = { .segment = NX2_GIB, .capacity = 8 * NX2_GIB, .most = 256 * NX2_GIB, .fs = 8 * NX2_GIB,
				 .card = 60 * NX2_GIB, .card_free = 20 * NX2_GIB + 5 };
	CHECK(nx2_disk_growth(&g) == 17 * NX2_GIB);        /* 3 stay */
	g.card_free = 3 * NX2_GIB + NX2_GIB - 1;
	CHECK(!nx2_disk_growth(&g));                       /* no whole segment above the reserve */
	g.card_free = 0;
	CHECK(!nx2_disk_growth(&g));
	g.capacity = 10 * NX2_GIB;
	CHECK(nx2_disk_growth(&g) == 2 * NX2_GIB);         /* they are there already */
	g.card = 0;
	CHECK(nx2_disk_growth(&g) == 2 * NX2_GIB);
	g = (struct nx2_grow_in){ NX2_GIB, 8 * NX2_GIB, 256 * NX2_GIB, 8 * NX2_GIB, 1900 * NX2_GIB, 1800 * NX2_GIB, 0 };
	CHECK(nx2_disk_growth(&g) == 248 * NX2_GIB);
	g.limit_gb = 16;
	CHECK(nx2_disk_growth(&g) == 8 * NX2_GIB);
	g.fs = g.capacity = 16 * NX2_GIB;
	CHECK(!nx2_disk_growth(&g));
	g.fs = g.capacity = 20 * NX2_GIB;                  /* the limit came later */
	CHECK(!nx2_disk_growth(&g));
	g.limit_gb = -1;
	g.capacity = 30 * NX2_GIB;
	CHECK(!nx2_disk_growth(&g));
	g.limit_gb = 0;
	g.fs = 0;
	CHECK(!nx2_disk_growth(&g));                       /* not ext4 */
	CHECK(nx2_disk_usable(0) == 0 && nx2_disk_usable(NX2_GIB) > 950 * MIB && nx2_disk_usable(NX2_GIB) < 960 * MIB);
	return 0;
}

static int io(struct nx2_blk *b, unsigned type, uint64_t at, void *data, size_t len)
{
	struct iovec v = { data, len };
	struct lkl_blk_req r = { .type = type, .sector = at / 512, .count = data ? 1 : 0, .buf = &v };
	struct lkl_disk d = { .handle = b, .ops = &lkl_dev_blk_ops };
	return lkl_dev_blk_ops.request(d, &r);
}

/* The superblock that makes the file system larger is the last to reach the
 * card, and everybody who reads it before that gets it all the same. */
static int last_super(struct nx2_blk *b, const char *base, uint64_t from, uint64_t to)
{
	static unsigned char block[8192], in[8192], disk[8192];
	char p[300];
	snprintf(p, sizeof(p), "%s.000", base);
	int fd = open(p, O_RDONLY);
	CHECK(fd >= 0);
	memset(block, 7, sizeof(block));
	memset(block + 1024, 0, 1024);
	uint32_t blocks = (uint32_t)(to / 4096);
	memcpy(block + 1028, &blocks, 4);
	block[1024 + 0x18] = 2;
	block[1024 + 0x38] = 0x53;
	block[1024 + 0x39] = 0xef;
	CHECK(!io(b, LKL_DEV_BLK_TYPE_READ, 0, in, 8192));          /* now the cache has the old one */
	CHECK(!io(b, LKL_DEV_BLK_TYPE_WRITE, 0, block, 8192));      /* together with the block after it */
	CHECK(pread(fd, disk, 8192, 0) == 8192 && nx2_ext4_bytes(disk + 1024) == from && disk[4096] == 7);
	CHECK(!io(b, LKL_DEV_BLK_TYPE_READ, 0, in, 8192) && !memcmp(in, block, 8192));
	CHECK(!io(b, LKL_DEV_BLK_TYPE_READ, 512, in, 6144) && !memcmp(in, block + 512, 6144));
	struct iovec v = { in, 4096 };
	CHECK(!nx2_blk_read_cached(b, 0, &v, 1));                   /* not at once: the cache does not know it */
	CHECK(!io(b, LKL_DEV_BLK_TYPE_FLUSH, 0, NULL, 0));
	CHECK(pread(fd, disk, 8192, 0) == 8192 && !memcmp(disk, block, 8192));
	CHECK(!io(b, LKL_DEV_BLK_TYPE_READ, 0, in, 8192) && !memcmp(in, block, 8192));
	block[100] = 9;                                             /* the same size: as any other write */
	CHECK(!io(b, LKL_DEV_BLK_TYPE_WRITE, 0, block, 4096));
	CHECK(pread(fd, disk, 4096, 0) == 4096 && disk[100] == 9);
	return close(fd);
}

static int make(const char *base, int i, off_t size)
{
	char p[300];
	snprintf(p, sizeof(p), "%s.%03d", base, i);
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644), bad = fd < 0 || ftruncate(fd, size);
	return close(fd) || bad;
}

/* a superblock that says how large the file system is */
static int super(const char *base, uint64_t bytes)
{
	unsigned char sb[1024] = { 0 };
	uint32_t blocks = (uint32_t)(bytes / 4096);
	char p[300];
	memcpy(sb + 4, &blocks, 4);
	sb[0x18] = 2;
	sb[0x38] = 0x53;
	sb[0x39] = 0xef;
	snprintf(p, sizeof(p), "%s.000", base);
	int fd = open(p, O_RDWR), bad = fd < 0 || pwrite(fd, sb, sizeof(sb), 1024) != sizeof(sb);
	return close(fd) || bad;
}

static int parts(const char *dir)
{
	enum { SEG = 1 << 20 };
	static unsigned char out[8192], in[8192];
	char base[256], p[300];
	struct stat st;
	mkdir(dir, 0755);
	snprintf(base, sizeof(base), "%s/root", dir);
	for (int i = 0; i < 60; i++) {
		snprintf(p, sizeof(p), "%s.%03d", base, i);
		unlink(p);
	}
	setenv("NX2_BLK_OPEN", "3", 1);
	CHECK(!make(base, 0, SEG) && !make(base, 1, SEG) && !super(base, 2 * SEG));
	snprintf(p, sizeof(p), "%s.grow", base);
	int fd = open(p, O_CREAT | O_RDWR, 0644);
	CHECK(fd >= 0 && !close(fd));
	struct nx2_blk *b = nx2_blk_open(base, 0);
	CHECK(b && stat(p, &st));                    /* what a crash left is gone */
	struct nx2_blk_shape s;
	nx2_blk_shape(b, &s);
	CHECK(s.segment == SEG && s.capacity == 2 * SEG && s.fs == 2 * SEG && s.most == 256 * SEG);
	memset(out, 1, sizeof(out));
	CHECK(io(b, LKL_DEV_BLK_TYPE_WRITE, 2 * SEG, out, 4096) == LKL_DEV_BLK_STATUS_IOERR);
	volatile int stop = 1;
	CHECK(nx2_blk_extend(b, &stop) == -ECANCELED && stat(p, &st));
	stop = 0;
	/* 48 more, three open at a time; each written to over its border */
	for (int i = 2; i < 50; i++) {
		CHECK(!nx2_blk_extend(b, &stop));
		memset(out, i, sizeof(out));
		CHECK(!io(b, LKL_DEV_BLK_TYPE_WRITE, (uint64_t)i * SEG - 4096, out, sizeof(out)));
	}
	CHECK(!io(b, LKL_DEV_BLK_TYPE_FLUSH, 0, NULL, 0));
	CHECK(!last_super(b, base, 2 * SEG, 3 * SEG));
	CHECK(!super(base, 2 * SEG));
	int open_now = 0;
	for (int f = 3; f < 200; f++)
		open_now += fcntl(f, F_GETFD) >= 0 && !fstat(f, &st) && S_ISREG(st.st_mode) && st.st_size == SEG;
	CHECK(open_now == 3);
	for (int round = 0; round < 2; round++) {
		for (int i = 49; i >= 2; i--) {
			CHECK(!io(b, LKL_DEV_BLK_TYPE_READ, (uint64_t)i * SEG - 4096, in, sizeof(in)));
			for (unsigned k = 0; k < sizeof(in); k++)
				CHECK(in[k] == i);
		}
		nx2_blk_close(b);
		b = nx2_blk_open(base, 0);   /* as after a restart */
		CHECK(b);
	}
	nx2_blk_close(b);

	/* a segment is missing at the end, in the middle, is too short, too long */
	CHECK(!super(base, 50ULL * SEG));
	snprintf(p, sizeof(p), "%s.049", base);
	CHECK(!rename(p, "moved") && !nx2_blk_open(base, 0) && strstr(nx2_blk_problem(), "root.049"));
	CHECK(!rename("moved", p) && (b = nx2_blk_open(base, 0)));
	nx2_blk_close(b);
	CHECK(!truncate(p, SEG / 2) && !nx2_blk_open(base, 0) && strstr(nx2_blk_problem(), "too short"));
	CHECK(!truncate(p, SEG));
	snprintf(p, sizeof(p), "%s.020", base);
	CHECK(!rename(p, "moved") && !nx2_blk_open(base, 0) && nx2_blk_problem()[0]);
	CHECK(!rename("moved", p) && !truncate(p, SEG / 2) && !nx2_blk_open(base, 0) && strstr(nx2_blk_problem(), "root.020"));
	CHECK(!truncate(p, 2 * SEG) && !nx2_blk_open(base, 0) && strstr(nx2_blk_problem(), "root.020"));
	CHECK(!truncate(p, SEG) && (b = nx2_blk_open(base, 0)));
	nx2_blk_close(b);
	/* too short, but the file system ends before it: completed, and more can follow */
	CHECK(!super(base, 40ULL * SEG));
	snprintf(p, sizeof(p), "%s.049", base);
	CHECK(!truncate(p, SEG / 4) && (b = nx2_blk_open(base, 0)));
	nx2_blk_shape(b, &s);
	CHECK(s.capacity == 50ULL * SEG && s.fs == 40ULL * SEG && !nx2_blk_extend(b, NULL));
	nx2_blk_close(b);
	for (int i = 0; i < 51; i++) {
		snprintf(p, sizeof(p), "%s.%03d", base, i);
		CHECK(!unlink(p));
	}
	CHECK(!nx2_blk_open(base, 0) && strstr(nx2_blk_problem(), "root.000"));
	return rmdir(dir) != 0;
}

static volatile int watch_end;
static uint64_t told_first, told_most;
static void watch(void *arg)
{
	(void)arg;
	while (!watch_end) {
		struct lkl_statfs fs;
		if (!lkl_sys_statfs("/", &fs)) {
			nx2k_disk_statfs(&fs);
			uint64_t all = (uint64_t)fs.f_blocks * 4096;
			if (!told_first)
				told_first = all;
			if (all > told_most)
				told_most = all;
		}
		nx2h_sleep_ns(500000);
	}
}

/* After an error of the kernel: worth another try? (with_more_disk in dispatch.c) */
static int again(long r, int *same)
{
	int more = r == -LKL_ENOSPC && *same < 2 ? nx2k_disk_need(0) : 0;
	*same = more == 1 ? *same + 1 : 0;
	return more;
}

/* the first n files of fill() have what was written to them */
static int compare(unsigned n)
{
	static unsigned back[1 << 18];
	for (unsigned i = 0; i < n; i++) {
		char p[40];
		snprintf(p, sizeof(p), "/file-%u", i);
		long fd = lkl_sys_open(p, LKL_O_RDONLY, 0);
		CHECK(fd >= 0);
		size_t done = 0;
		for (long r; done < sizeof(back) && (r = lkl_sys_read((unsigned)fd, (char *)back + done, sizeof(back) - done)) > 0;)
			done += (size_t)r;
		CHECK(done == sizeof(back) && !lkl_sys_close((unsigned)fd));
		for (unsigned k = 0; k < 1 << 18; k++)
			CHECK(back[k] == i * 2654435761u + k);
	}
	return 0;
}

/* Writes files of 1 MiB until the disk is full or has <want> MiB, waiting for
 * room as the system call dispatcher does; then compares all of them. */
static int fill(uint64_t want, uint64_t largest)
{
	static unsigned data[1 << 18];
	char p[600], mnt[64], line[100], more[240];
	struct lkl_statfs fs;
	snprintf(p, sizeof(p), "%s/disk/root", nx2h_app_dir());
	struct nx2_blk *b = nx2_blk_open(p, 0);
	CHECK(b && !nx2_blk_add(b));
	CHECK(!nx2k_start(64 * MIB, NULL) && !nx2k_mount_root(mnt, sizeof(mnt)));
	CHECK(!lkl_sys_chroot(mnt) && !lkl_sys_chdir("/"));
	lkl_sys_mkdir("/dev", 0755);
	CHECK(!lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
	for (int i = 0; i < 3; i++)
		CHECK(lkl_sys_open("/dev/null", LKL_O_RDWR, 0) == i);
	nx2k_disk_grow_start();
	/* a wish that cannot be fulfilled changes nothing, one that can is */
	struct nx2_blk_shape s;
	nx2h_sleep_ns(300000000);
	nx2_blk_shape(b, &s);
	uint64_t before = s.capacity;
	CHECK(!nx2k_disk_need(1ULL << 50));
	nx2_blk_shape(b, &s);
	CHECK(s.capacity == before);
	if (getenv("NX2_GROW_WISH")) {
		uint64_t wish = strtoull(getenv("NX2_GROW_WISH"), NULL, 10) * MIB;
		CHECK(nx2k_disk_need(wish) == 2 && !lkl_sys_statfs("/", &fs) && (uint64_t)fs.f_bavail * 4096 >= wish);
	}
	/* the space that programs are told of never becomes more by growing */
	nx2h_thread_t watcher;
	CHECK(!nx2h_thread_create(&watcher, watch, NULL, NULL, 256 * 1024, -1));
	/* files that were safe before a crash are so after it */
	if (getenv("NX2_GROW_SYNCED") && compare((unsigned)atoi(getenv("NX2_GROW_SYNCED"))))
		return 1;
	int sync_at = getenv("NX2_GROW_SYNC") ? atoi(getenv("NX2_GROW_SYNC")) : -1;
	unsigned n = 0;
	int full = 0, wait = getenv("NX2_GROW_WAIT") != NULL;
	for (; n < want && !full; n++) {
		if ((int)n == sync_at)
			CHECK(!lkl_sys_sync());
		snprintf(p, sizeof(p), "/file-%u", n);
		long fd;
		int same = 0;
		do
			fd = lkl_sys_open(p, LKL_O_CREAT | LKL_O_WRONLY, 0644);
		while (again(fd, &same));
		if (fd == -LKL_ENOSPC)
			break;
		CHECK(fd >= 0);
		for (unsigned k = 0; k < 1 << 18; k++)
			data[k] = n * 2654435761u + k;
		for (size_t done = 0; done < sizeof(data);) {
			long r = lkl_sys_write((unsigned)fd, (char *)data + done, sizeof(data) - done);
			if (again(r, &same))
				continue;
			if (r == -LKL_ENOSPC && wait) {   /* until somebody makes room on the card */
				printf("full after %u files, waiting\n", n);
				fflush(stdout);
				for (int i = 0; i < 60 && !nx2k_disk_need(0); i++)
					nx2h_sleep_ns(500000000);
				wait = 0;
				same = 0;
				continue;
			}
			if (r == -LKL_ENOSPC) {
				full = 1;
				break;
			}
			CHECK(r > 0);
			done += (size_t)r;
		}
		CHECK(!lkl_sys_close((unsigned)fd));
		if (full)
			CHECK(!lkl_sys_unlink(p));
	}
	n -= full;
	watch_end = 1;
	nx2h_thread_join(watcher);
	printf("total space told: %llu MiB at first, %llu at most\n", (unsigned long long)(told_first >> 20),
	       (unsigned long long)(told_most >> 20));
	CHECK(told_first && (getenv("NX2_GROW_WAIT") || told_most <= told_first + 2 * MIB));
	CHECK(!lkl_sys_sync());
	CHECK(!lkl_sys_statfs("/", &fs));
	uint64_t inside = (uint64_t)fs.f_bavail * 4096;
	nx2k_disk_statfs(&fs);
	uint64_t with = (uint64_t)fs.f_bavail * 4096;
	nx2_blk_shape(b, &s);
	nx2k_disk_text(line, sizeof(line), more, sizeof(more));
	printf("%u files, %s; disk %llu MiB, free %llu MiB (%llu with growth)\n%s\n%s\n", n, full ? "full" : "enough",
	       (unsigned long long)(s.capacity >> 20), (unsigned long long)(inside >> 20), (unsigned long long)(with >> 20),
	       line, more);
	CHECK(s.capacity <= largest * MIB && with >= inside);
	if (full)
		CHECK(with < 2 * MIB + s.segment / 20);
	/* what is compared below comes from the disk */
	lkl_sys_mkdir("/proc", 0755);
	CHECK(!lkl_sys_mount("proc", "/proc", "proc", 0, NULL));
	long drop = lkl_sys_open("/proc/sys/vm/drop_caches", LKL_O_WRONLY, 0);
	CHECK(drop >= 0 && lkl_sys_write((unsigned)drop, "3", 1) == 1 && !lkl_sys_close((unsigned)drop));
	CHECK(!lkl_sys_umount("/proc", 0));
	if (compare(n))
		return 1;
	nx2k_disk_grow_stop();
	CHECK(!nx2k_disk_need(0));   /* nobody waits for a thread that is gone */
	lkl_sys_umount("/dev", 0);
	CHECK(!lkl_sys_mount(NULL, "/", NULL, LKL_MS_REMOUNT | LKL_MS_RDONLY, NULL));
	nx2k_stop();
	struct nx2_blk_stats io_;
	nx2_blk_stats(b, &io_);
	nx2_blk_close(b);
	CHECK(!io_.errors);
	printf("OK\n");
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "policy"))
		return policy();
	CHECK(argc >= 3 && !nx2h_init());
	if (!strcmp(argv[1], "parts"))
		return parts(argv[2]);
	struct nx2diag_options o = { .directory = nx2h_diag_dir(), .app = "NX2PC", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = "test", .echo_stderr = 1, .min_level = 0 };
	nx2diag_open(&o, NULL);
	CHECK(argc == 4 && !strcmp(argv[1], "fill"));
	int bad = fill(strtoull(argv[2], NULL, 10), strtoull(argv[3], NULL, 10));
	nx2diag_close(bad ? "failed" : "normal");
	return bad;
}
