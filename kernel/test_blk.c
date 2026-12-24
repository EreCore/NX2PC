/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Test the actual virtio callback against a private, unmounted segment. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <lkl.h>
#include <lkl_host.h>
#include "nx2blk.h"
#include "nx2host.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int submit(struct nx2_blk *b, unsigned type, void *data)
{
	struct iovec vec[] = { {data, 512}, {data ? (char *)data + 512 : NULL, 3584} };
	struct lkl_blk_req req = { .type = type, .count = data ? 2 : 0, .buf = vec };
	struct lkl_disk disk = { .handle = b, .ops = &lkl_dev_blk_ops };
	return lkl_dev_blk_ops.request(disk, &req);
}

static int access_disk(struct nx2_blk *b, unsigned type, uint64_t sector, void *data, size_t len)
{
	struct iovec vec = { data, len };
	struct lkl_blk_req req = { .type = type, .sector = sector, .count = 1, .buf = &vec };
	struct lkl_disk disk = { .handle = b, .ops = &lkl_dev_blk_ops };
	return lkl_dev_blk_ops.request(disk, &req);
}

#define READ LKL_DEV_BLK_TYPE_READ
#define WRITE LKL_DEV_BLK_TYPE_WRITE
struct worker { struct nx2_blk *b; int failed; };
static void run_io(void *arg)
{
	struct worker *w = arg;
	unsigned char block[4096];
	for (int i = 1; i <= 100; i++) {
		memset(block, i, sizeof(block));
		if (submit(w->b, WRITE, block) || submit(w->b, READ, block))
			w->failed = 1;
		for (unsigned j = 1; j < sizeof(block); j++)
			if (block[j] != block[0])
				w->failed = 1;
	}
}

static int cache_test(const char *base, const char *path, int enabled)
{
	char last[80];
	snprintf(last, sizeof(last), "%s.001", base);
	FILE *f = fopen(last, "wx");
	CHECK(f && !ftruncate(fileno(f), 4096) && !fclose(f));
	struct nx2_blk *b = nx2_blk_open(base, 0);
	CHECK(b);
	unsigned char data[4096] = {0};
	struct nx2_blk_stats io;
	CHECK(!submit(b, READ, data) && !submit(b, READ, data));
	nx2_blk_stats(b, &io);
	CHECK(io.cache_size == (enabled ? 1 << 20 : 0));
	CHECK(io.card_reads == (enabled ? 1 : 4));
	CHECK(io.misses == (enabled ? 1 : 0) && io.hits == (enabled ? 3 : 0));
	/* Sequential 4 KiB requests, followed by a hit in the prefetched tail. */
	CHECK(!access_disk(b, READ, 8, data, 4096));
	CHECK(!access_disk(b, READ, 16, data, 4096));
	nx2_blk_stats(b, &io);
	CHECK(io.card_reads == (enabled ? 2 : 6));
	for (int i = 1; i < 16; i++)
		CHECK(!access_disk(b, READ, i * 128, data, 4096));
	CHECK(!access_disk(b, READ, 0, data, 4096));
	CHECK(!access_disk(b, READ, 16 * 128, data, 4096));
	nx2_blk_stats(b, &io);
	uint64_t count = io.card_reads;
	CHECK(!access_disk(b, READ, 0, data, 4096));
	CHECK(!access_disk(b, READ, 128, data, 4096)); /* evicted, unlike chunk 0 */
	nx2_blk_stats(b, &io);
	CHECK(io.card_reads == count + (enabled ? 1 : 2));

	/* Span two segments, overwrite a sector in each and flush. */
	int sector = 17 * 128 - 4;
	CHECK(!access_disk(b, READ, sector, data, 4096));
	memset(data, 0xa5, 1024);
	CHECK(!access_disk(b, WRITE, sector + 3, data, 1024));
	CHECK(!submit(b, LKL_DEV_BLK_TYPE_FLUSH_OUT, NULL));
	CHECK(!access_disk(b, READ, sector, data, 4096));
	for (int i = 0; i < 4096; i++)
		CHECK(data[i] == (i >= 1536 && i < 2560 ? 0xa5 : 0));
	CHECK(access_disk(b, WRITE, sector + 5, data, 4096) == LKL_DEV_BLK_STATUS_IOERR);
	CHECK(access_disk(b, READ, UINT64_MAX, data, 512) == LKL_DEV_BLK_STATUS_IOERR);
	struct worker workers[2] = {{b, 0}, {b, 0}};
	nx2h_thread_t t[2];
	for (int i = 0; i < 2; i++)
		CHECK(!nx2h_thread_create(&t[i], run_io, workers + i, NULL, 131072, -1));
	for (int i = 0; i < 2; i++)
		CHECK(!nx2h_thread_join(t[i]) && !workers[i].failed);
	nx2_blk_close(b);
	b = nx2_blk_open(base, 1);
	CHECK(b && !access_disk(b, READ, sector + 3, data, 1024));
	CHECK(data[0] == 0xa5 && data[1023] == 0xa5);
	CHECK(submit(b, WRITE, data) == LKL_DEV_BLK_STATUS_IOERR);
	nx2_blk_close(b);
	struct nx2h_stats st;
	nx2h_stats(&st);
	CHECK(!st.mem_used);
	CHECK(!unlink(last) && !unlink(path));
	return 0;
}

static void noop(void *arg) {}

int main(int argc, char **argv)
{
	CHECK(argc == 2 && !nx2h_init());
	char dir[] = "blk-XXXXXX", path[64], base[64];
	CHECK(mkdtemp(dir));
	snprintf(path, sizeof(path), "%s/root.000", dir);
	snprintf(base, sizeof(base), "%s/root", dir);
	FILE *f = fopen(path, "wx");
	int cache = !strcmp(argv[1], "cache"), uncached = !strcmp(argv[1], "uncached");
	CHECK(f && !ftruncate(fileno(f), cache || uncached ? 17 * 65536 : 4096) && !fclose(f));
	if (cache || uncached) {
		CHECK(!cache_test(base, path, cache));
		return rmdir(dir) != 0;
	}
	struct nx2_blk *b = nx2_blk_open(base, 0);
	CHECK(b);
	unlink(path);
	rmdir(dir);

	char data[4096] = {42};
	struct nx2_blk_stats io;
	uint64_t t = nx2h_monotonic_ns();
	CHECK(!submit(b, LKL_DEV_BLK_TYPE_WRITE, data));
	if (!strcmp(argv[1], "slow")) {
		/* 1 MB/s, 10 ms latency, two iovecs in a single request */
		CHECK(nx2h_monotonic_ns() - t >= 14096000);
		CHECK(!submit(b, LKL_DEV_BLK_TYPE_FLUSH, NULL));
		nx2_blk_stats(b, &io);
		CHECK(io.wbytes == 4096 && io.flushes == 1 && io.service_ns >= 24096000);
	} else {
		uint64_t a = 0;
		int reserve = !strcmp(argv[1], "reserve");
		if (reserve) {
			struct nx2h_stats st;
			nx2h_stats(&st);
			CHECK(nx2h_info()->sysres_total - st.sysres_used == 32768);
			/* The normal guards must refuse an image and a thread while
			 * a buffer IPC still works exactly at the boundary. */
			void *p = nx2h_stage_alloc(4096);
			struct nx2h_range range = {0, 4096, NX2H_PROT_R};
			CHECK(p && nx2h_image_map(nx2h_info()->image_lo, p, 4096, &range, 1) == NX2H_ERESOURCE);
			nx2h_stage_free(p, 4096);
			nx2h_thread_t t;
			CHECK(nx2h_thread_create(&t, noop, NULL, NULL, 65536, -1) == NX2H_ERESOURCE);
			nx2h_stats(&st);
			CHECK(st.failures_eresource == 2 && nx2h_info()->sysres_total - st.sysres_used == 32768);
			/* A data mapping charges page tables, leaving <32 KiB. */
			CHECK(!nx2h_data_map(&a, 4096));
		}
		data[0] = 77;
		CHECK(submit(b, LKL_DEV_BLK_TYPE_READ, data) == LKL_DEV_BLK_STATUS_IOERR && errno == EIO);
		CHECK(data[0] == 77);
		CHECK(submit(b, LKL_DEV_BLK_TYPE_WRITE, data) == LKL_DEV_BLK_STATUS_IOERR && errno == EIO);
		CHECK(submit(b, LKL_DEV_BLK_TYPE_FLUSH, NULL) == LKL_DEV_BLK_STATUS_IOERR && errno == EIO);
		nx2_blk_stats(b, &io);
		CHECK(io.errors == 3 && !io.rbytes && !io.flushes && io.wbytes == sizeof(data));
		if (reserve) {
			CHECK(!nx2h_data_unmap(a, 4096));
			CHECK(!submit(b, LKL_DEV_BLK_TYPE_FLUSH, NULL));
			CHECK(!submit(b, LKL_DEV_BLK_TYPE_READ, data) && data[0] == 42);
		}
	}
	printf("OK %s: %llu IOERR, %.3f ms service\n", argv[1], (unsigned long long)io.errors, io.service_ns / 1e6);
	nx2_blk_close(b);
	return 0;
}
