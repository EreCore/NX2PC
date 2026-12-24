/* SPDX-License-Identifier: GPL-2.0-or-later
 * The disk of the guest kernel: a virtio-mmio block device (virtio 1.x, one
 * split queue) whose requests are served by a thread of its own.
 *
 * Why not upstream's tools/lkl/lib/virtio_blk.c: it serves a request inside
 * the driver's queue notify, that is with LKL's only CPU held. For the time
 * of every card access - 1 to 70 ms, 1.5 GiB while KDE and Firefox load -
 * no other guest thread could do a system call: the whole desktop stood
 * still whenever a program started. It also offered one segment per request
 * (4 KiB pieces, as the page cache has no large folios without an MMU).
 *
 * Here the notify only notes the request (kernel side, LKL CPU held), the
 * thread talks to the card and reports completion with an interrupt. What
 * the block cache holds is copied at once.
 *
 * Both sides run on different cores and the guest kernel is a uniprocessor
 * build without hardware barriers, so nothing here depends on them:
 *  - the available ring is read on the kernel side only;
 *  - the used ring has one lock, and every completion of the thread raises
 *    the interrupt whether the driver asked for one or not;
 *  - the interrupt status always reads "queue"; "configuration" is added when
 *    the disk has become larger, until the driver acknowledges it.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>

#include <lkl.h>
#include <lkl_host.h>
#include <lkl/linux/virtio_blk.h>
#include <lkl/linux/virtio_config.h>
#include <lkl/linux/virtio_ids.h>
#include <lkl/linux/virtio_ring.h>

#include "nx2flight.h"
#include "nx2blk.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "../rt/sync/sync.h"

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "virtio rings are little endian"
#endif

/* tools/lkl/lib/iomem.c */
struct lkl_iomem_ops {
	int (*read)(void *data, int offset, void *res, int size);
	int (*write)(void *data, int offset, void *value, int size);
};
void *register_iomem(void *data, int size, const struct lkl_iomem_ops *ops);
void unregister_iomem(void *base);

#define QNUM 256           /* descriptors */
#define SEGS 126           /* data segments of a request, plus header and status */
#define STACK (256 * 1024) /* the completion interrupt may run on it */

enum {
	R_MAGIC = 0x000, R_VERSION = 0x004, R_DEVICE_ID = 0x008, R_VENDOR_ID = 0x00c,
	R_DEV_FEATURES = 0x010, R_DEV_FEATURES_SEL = 0x014, R_DRV_FEATURES = 0x020, R_DRV_FEATURES_SEL = 0x024,
	R_QUEUE_SEL = 0x030, R_QUEUE_NUM_MAX = 0x034, R_QUEUE_NUM = 0x038, R_QUEUE_READY = 0x044,
	R_QUEUE_NOTIFY = 0x050, R_INT_STATUS = 0x060, R_INT_ACK = 0x064, R_STATUS = 0x070,
	R_DESC = 0x080, R_AVAIL = 0x090, R_USED = 0x0a0, R_CONFIG_GEN = 0x0fc, R_CONFIG = 0x100
};

static struct vblk {
	struct lkl_disk disk;
	struct lkl_virtio_blk_config config;
	uint64_t offered, accepted;
	uint32_t offered_sel, accepted_sel, queue_sel, status, num, ready;
	uint64_t ring[3];                   /* descriptor, driver (avail) and device (used) area */
	struct lkl_vring_desc *desc;
	struct lkl_vring_avail *avail;
	struct lkl_vring_used *used;
	uint16_t seen;                      /* next entry of the available ring */
	struct nx2_mutex used_lock;
	int irq;
	volatile uint32_t resized, generation;   /* a new size to tell; how many there were */
	void *base;
	/* requests for the thread: heads of descriptor chains */
	uint16_t fifo[QNUM];
	volatile uint32_t put, done;
	volatile int stop;
	nx2h_thread_t thread;
	int running;
	uint64_t served, at_once, bad;
} V;

/* One chain: header, data, status. 0 if it makes no sense. */
static int parse(uint16_t head, struct lkl_virtio_blk_outhdr **hdr, struct iovec *v, uint8_t **status)
{
	struct iovec part[SEGS + 2];
	int n = 0;
	for (uint32_t i = head;;) {
		if (i >= V.num || n == SEGS + 2)
			return -1;
		const struct lkl_vring_desc *d = &V.desc[i];
		part[n].iov_base = (void *)(uintptr_t)d->addr;
		part[n++].iov_len = d->len;
		if (!(d->flags & LKL_VRING_DESC_F_NEXT))
			break;
		i = d->next;
	}
	if (n < 2 || part[0].iov_len != sizeof(**hdr) || part[n - 1].iov_len != 1)
		return -1;
	*hdr = part[0].iov_base;
	*status = part[n - 1].iov_base;
	memcpy(v, part + 1, (size_t)(n - 2) * sizeof(*v));
	return n - 2;
}

static void finish(uint16_t head, uint32_t written)
{
	nx2_mutex_lock(&V.used_lock);
	uint16_t idx = V.used->idx;
	V.used->ring[idx & (V.num - 1)] = (struct lkl_vring_used_elem){ .id = head, .len = written };
	__atomic_store_n(&V.used->idx, (uint16_t)(idx + 1), __ATOMIC_SEQ_CST);
	nx2_mutex_unlock(&V.used_lock);
	lkl_trigger_irq(V.irq);
}

static void serve(uint16_t head)
{
	struct lkl_virtio_blk_outhdr *h;
	struct iovec v[SEGS];
	uint8_t *status;
	uint32_t written = 1;
	int n = parse(head, &h, v, &status);
	if (n < 0) {
		/* no place to put a status: the driver's request times out */
		V.bad++;
		NX2_LOGE(BLK, 11040, "malformed request %u", head);
		finish(head, 0);
		return;
	}
	struct lkl_blk_req r = { .type = h->type, .prio = h->ioprio, .sector = h->sector, .buf = v, .count = n };
	int rc = V.disk.ops->request(V.disk, &r);
	if (h->type == LKL_DEV_BLK_TYPE_READ && rc == LKL_DEV_BLK_STATUS_OK)
		for (int i = 0; i < n; i++)
			written += (uint32_t)v[i].iov_len;
	*status = (uint8_t)rc;
	V.served++;
	finish(head, written);
}

static void run(void *arg)
{
	(void)arg;
	for (;;) {
		uint32_t put = __atomic_load_n(&V.put, __ATOMIC_ACQUIRE);
		if (V.done == put) {
			if (__atomic_load_n(&V.stop, __ATOMIC_ACQUIRE))
				return;
			nx2h_wait_on_address(&V.put, put, 1000000000LL);
			continue;
		}
		nx2flight(NX2F_DISK, 0, V.done);
		serve(V.fifo[V.done % QNUM]);
		nx2flight(NX2F_DISKED, 0, V.done);
		__atomic_store_n(&V.done, V.done + 1, __ATOMIC_RELEASE);
	}
}

/* Kernel side, LKL CPU held. What the block cache has is answered here;
 * everything else must not keep the kernel waiting. */
static void notify(void)
{
	int wake = 0;
	if (!V.ready)
		return;
	while (V.seen != __atomic_load_n(&V.avail->idx, __ATOMIC_ACQUIRE)) {
		uint16_t head = V.avail->ring[V.seen++ & (V.num - 1)];
		struct lkl_virtio_blk_outhdr *h;
		struct iovec v[SEGS];
		uint8_t *status;
		int n = parse(head, &h, v, &status);
		if (n > 0 && h->type == LKL_DEV_BLK_TYPE_READ && nx2_blk_read_cached(V.disk.handle, h->sector, v, n)) {
			uint32_t written = 1;
			for (int i = 0; i < n; i++)
				written += (uint32_t)v[i].iov_len;
			*status = LKL_DEV_BLK_STATUS_OK;
			V.at_once++;
			finish(head, written);
			continue;
		}
		if (!V.running) {   /* no thread: as upstream */
			serve(head);
			continue;
		}
		/* never full: a chain has two descriptors or more */
		V.fifo[V.put % QNUM] = head;
		__atomic_store_n(&V.put, V.put + 1, __ATOMIC_RELEASE);
		wake = 1;
	}
	/* the driver's kick_prepare compares with this: tell about the next one */
	*(volatile uint16_t *)&V.used->ring[V.num] = V.seen;
	if (wake)
		nx2h_wake_address(&V.put, 1);
}

static void drain(void)
{
	/* The thread only tries to take the LKL CPU, so it gets through while
	 * the caller holds it. */
	while (V.running && __atomic_load_n(&V.done, __ATOMIC_ACQUIRE) != V.put)
		nx2h_sleep_ns(200000);
}

static int reg_read(void *data, int off, void *res, int size)
{
	(void)data;
	if (off >= R_CONFIG) {
		off -= R_CONFIG;
		if (size < 0 || off + size > (int)sizeof(V.config))
			return -LKL_EINVAL;
		memcpy(res, (char *)&V.config + off, (size_t)size);
		return 0;
	}
	if (size != 4)
		return -LKL_EINVAL;
	uint32_t v;
	switch (off) {
	case R_MAGIC: v = 0x74726976; break;
	case R_VERSION: v = 2; break;
	case R_DEVICE_ID: v = LKL_VIRTIO_ID_BLOCK; break;
	case R_VENDOR_ID: v = 0; break;
	case R_DEV_FEATURES: v = (uint32_t)(V.offered >> (V.offered_sel ? 32 : 0)); break;
	case R_QUEUE_NUM_MAX: v = V.queue_sel ? 0 : QNUM; break;
	case R_QUEUE_READY: v = V.queue_sel ? 0 : V.ready; break;
	case R_INT_STATUS:   /* VIRTIO_MMIO_INT_VRING, VIRTIO_MMIO_INT_CONFIG */
		v = 1 | (__atomic_load_n(&V.resized, __ATOMIC_ACQUIRE) ? 2 : 0);
		break;
	case R_STATUS: v = V.status; break;
	case R_CONFIG_GEN: v = __atomic_load_n(&V.generation, __ATOMIC_ACQUIRE); break;
	default: return -1;
	}
	memcpy(res, &v, 4);
	return 0;
}

static int reg_write(void *data, int off, void *res, int size)
{
	(void)data;
	if (off >= R_CONFIG || size != 4)
		return -LKL_EINVAL;
	uint32_t v;
	memcpy(&v, res, 4);
	switch (off) {
	case R_DEV_FEATURES_SEL: V.offered_sel = v; break;
	case R_DRV_FEATURES_SEL: V.accepted_sel = v; break;
	case R_DRV_FEATURES:
		V.accepted = V.accepted_sel ? (V.accepted & 0xffffffffu) | (uint64_t)v << 32
					    : (V.accepted & ~0xffffffffULL) | v;
		break;
	case R_QUEUE_SEL: V.queue_sel = v; break;
	case R_QUEUE_NUM:
		if (!V.queue_sel && v && v <= QNUM && !(v & (v - 1)))
			V.num = v;
		break;
	case R_DESC: case R_AVAIL: case R_USED:
		V.ring[(off - R_DESC) / 16] = (V.ring[(off - R_DESC) / 16] & ~0xffffffffULL) | v;
		break;
	case R_DESC + 4: case R_AVAIL + 4: case R_USED + 4:
		V.ring[(off - R_DESC) / 16] = (V.ring[(off - R_DESC) / 16] & 0xffffffffu) | (uint64_t)v << 32;
		break;
	case R_QUEUE_READY:
		if (V.queue_sel)
			break;
		if (!v)
			drain();
		V.desc = (void *)(uintptr_t)V.ring[0];
		V.avail = (void *)(uintptr_t)V.ring[1];
		V.used = (void *)(uintptr_t)V.ring[2];
		V.seen = 0;
		V.ready = v && V.num && V.desc && V.avail && V.used;
		break;
	case R_QUEUE_NOTIFY:
		if (!v)
			notify();
		break;
	case R_INT_ACK:
		if (v & 2)
			__atomic_store_n(&V.resized, 0, __ATOMIC_RELEASE);
		break;
	case R_STATUS:
		if (!v) {   /* reset: no request may touch guest memory afterwards */
			drain();
			V.ready = 0;
			V.accepted = 0;
		} else if ((v & LKL_VIRTIO_CONFIG_S_FEATURES_OK) &&
			   ((V.accepted & ~V.offered) || !(V.accepted & 1ULL << LKL_VIRTIO_F_VERSION_1) ||
			    !(V.accepted & 1ULL << LKL_VIRTIO_RING_F_EVENT_IDX))) {
			v &= ~(uint32_t)LKL_VIRTIO_CONFIG_S_FEATURES_OK;
		}
		V.status = v;
		break;
	default:
		return -1;
	}
	return 0;
}

static const struct lkl_iomem_ops vblk_regs = { .read = reg_read, .write = reg_write };

int nx2_vblk_add(struct lkl_disk disk)
{
	unsigned long long bytes;
	if (V.base || lkl_is_running() || disk.ops->get_capacity(disk, &bytes))
		return -LKL_EINVAL;
	memset(&V, 0, sizeof(V));
	V.disk = disk;
	nx2_mutex_init(&V.used_lock, 0);
	V.offered = 1ULL << LKL_VIRTIO_F_VERSION_1 | 1ULL << LKL_VIRTIO_RING_F_EVENT_IDX |
		    1ULL << LKL_VIRTIO_BLK_F_FLUSH |   /* a volatile cache: the kernel sends flushes */
		    1ULL << LKL_VIRTIO_BLK_F_SEG_MAX;
	V.config.capacity = bytes / 512;
	V.config.seg_max = SEGS;
	V.irq = lkl_get_free_irq("virtio");
	if (V.irq < 0)
		return V.irq;
	const int size = R_CONFIG + (int)sizeof(V.config);
	V.base = register_iomem(&V, size, &vblk_regs);
	if (!V.base) {
		lkl_put_irq(V.irq, "virtio");
		return -LKL_ENOMEM;
	}
	size_t len = strlen(lkl_virtio_devs);
	int n = snprintf(lkl_virtio_devs + len, sizeof(lkl_virtio_devs) - len, " virtio_mmio.device=%d@0x%llx:%d", size,
			 (unsigned long long)(uintptr_t)V.base, V.irq);
	if (n < 0 || (size_t)n >= sizeof(lkl_virtio_devs) - len) {
		lkl_virtio_devs[len] = 0;
		unregister_iomem(V.base);
		lkl_put_irq(V.irq, "virtio");
		V.base = NULL;
		return -LKL_ENOMEM;
	}
	const char *e = getenv("NX2_BLK_SYNC");   /* comparison: as before, in the kernel's context */
	if (!(e && *e == '1')) {
		V.running = !nx2h_thread_create(&V.thread, run, NULL, NULL, STACK, -1);
		if (!V.running)
			NX2_LOGW(BLK, 11041, "no thread for the disk: requests run in the kernel's context");
	}
	return 0;
}

/* The driver reads the size again in a work item of its own, some time after
 * this returns. Any host thread, while the kernel runs. */
void nx2_vblk_resized(uint64_t bytes)
{
	if (!V.base)
		return;
	V.config.capacity = bytes / 512;
	__atomic_add_fetch(&V.generation, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&V.resized, 1, __ATOMIC_SEQ_CST);
	lkl_trigger_irq(V.irq);
}

/* After the kernel has stopped, before the segments are closed. */
void nx2_vblk_stop(void)
{
	if (!V.base)
		return;
	if (V.running) {
		__atomic_store_n(&V.stop, 1, __ATOMIC_RELEASE);
		nx2h_wake_address(&V.put, 1);
		nx2h_thread_join(V.thread);
		V.running = 0;
	}
	NX2_LOGI(BLK, 11042, "disk requests: %llu by the thread, %llu from the cache at once, %llu malformed",
		 (unsigned long long)V.served, (unsigned long long)V.at_once, (unsigned long long)V.bad);
	unregister_iomem(V.base);
	V.base = NULL;
}
