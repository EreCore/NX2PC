/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2host for Horizon (Nintendo Switch 2, libounce + ldr:ro JIT mapping).
 *
 * Memory layout inside a game-hosted Horizon user process:
 *   data   page-aligned heap memory, svcSetMemoryPermission R/RW/none.
 *          The loader-provided game process environment (main.npdm ACI0)
 *          permits only SVC 01-29, 34, 35, 40-45, 51, 52: no
 *          svcMapPhysicalMemory (2C/2D) and no resource-limit queries
 *          (30/31). Calling an unpermitted SVC ends it at once; that
 *          killed every 0.2.1 start in stage 4 (resource limits). hbloader's
 *          syscall hints claim nearly every SVC, so they cannot tell.
 *          tools/check-svc.py refuses NROs that contain a forbidden SVC.
 *   images via ldr:ro JIT session handed by hbloader:
 *          MapJitImage (65017), UnmapJitCode (65011), WriteCode (65018).
 *          Standard Switch 2 ldr:ro JIT IPC extension protocol (client side only).
 * Every resource the game's process has is reported at start
 * (system resource, memory, heap) - the sandbox's profiles are corrected
 * from these lines.
 */
#include <errno.h>
#include <malloc.h>
#include <setjmp.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <switch.h>
#include <switch2/memory/heap.h>


#include "nx2host.h"
#include "nx2gpu.h"
#include "nx2hud.h"
#include "stage_reserve.h"
#include "exit_policy.h"
#include "../extents.h"
#include "clock_anchor.h"
#include "nx2diag.h"
#include "nx2flight.h"
#include "nx2trace.h"

#define GiB (1ULL << 30)
#define TWO_MIB (2ULL << 20)
#define RO_MAP_JIT_IMAGE 65017
#define RO_UNMAP_JIT_CODE 65011
#define RO_RELEASE_JIT_CODE 65012
#define RO_WRITE_CODE 65018

static struct nx2h_info info;
static struct nx2h_stats st;
static Mutex lock;
static Service ro;
static int ro_ok;
static uint64_t mem_budget;
static struct stage_reserve emergency;
/* Guest data and the pages of code images: one block of the heap of their
 * own (host/extents.h). What else needs memory - LKL's own 512 MiB, the GPU
 * driver, the platform - has the rest, HOST_PART. */
#define HOST_PART (2560ULL << 20)
static struct nx2_extents guest;
static void *guest_block;
static u64 proc_core_mask;
static int core_ids[8];
static int core_count;
static _Atomic unsigned core_rr;
static uint64_t main_tls_key;
static nx2h_guest_fault_fn volatile guest_fault_hook;
static volatile int fatal_shutdown_flag;
static char fatal_reason_buf[160];
static volatile int main_recovery_armed;
static jmp_buf *volatile main_recovery_jb;
extern char *fake_heap_start, *fake_heap_end;   /* libounce's heap (its __libnx_initheap) */

typedef struct { u64 offset, size; u32 permission, reserved; } RoImageRange;
typedef struct { u64 address; u32 size, flags; } RoCodeWrite;

const char *nx2h_strerror(int e)
{
	switch (e) {
	case NX2H_OK: return "ok";
	case NX2H_ENOMEM: return "out of memory";
	case NX2H_ERESOURCE: return "kernel system resource exhausted (0xce01)";
	case NX2H_ELIMIT: return "resource limit reached (0x10801)";
	case NX2H_EINVAL: return "invalid argument";
	case NX2H_ENOSPACE: return "no free address range";
	case NX2H_EMAPS: return "RO mapping failed (see code 4120 for the service result)";
	case NX2H_EIO: return "I/O error";
	case NX2H_ETIMEDOUT: return "timed out";
	case NX2H_EAGAIN: return "try again";
	default: return "?";
	}
}

static int map_rc(Result rc)
{
	if (R_SUCCEEDED(rc))
		return 0;
	if (rc == 0xce01)
		return NX2H_ERESOURCE;
	if (rc == 0x10801)
		return NX2H_ELIMIT;
	if (R_DESCRIPTION(rc) == KernelError_OutOfMemory || rc == 0xd001)
		return NX2H_ENOMEM;
	return NX2H_EINVAL;
}

static u64 get_info(u32 id, Handle h, u64 sub)
{
	u64 v = 0;
	svcGetInfo(&v, id, h, sub);
	return v;
}

static void log_limits(void)
{
	/* svcGetResourceLimitLimitValue/CurrentValue (30/31) are not in the
	 * host process SVC list: report what svcGetInfo gives instead */
	info.thread_limit = 0;
	NX2_LOGI(RES, 2010, "resource limits: not queried (SVC 30/31 not permitted for this process); memory %llu/%llu MiB, "
		 "system resource %llu/%llu KiB",
		 (unsigned long long)(get_info(InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0) >> 20),
		 (unsigned long long)(info.mem_total >> 20),
		 (unsigned long long)(get_info(InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0) >> 10),
		 (unsigned long long)(info.sysres_total >> 10));
}

int nx2h_init(void)
{
	mutexInit(&lock);
	main_tls_key = (uint64_t)(uintptr_t)armGetTls();
	NX2_OP(BOOT, 2201, "nx2h_init: svcGetInfo program/memory");
	Handle self = CUR_PROCESS_HANDLE;
	snprintf(info.platform, sizeof(info.platform), "horizon");
	u64 pid = get_info(InfoType_ProgramId, self, 0);
	snprintf(info.host_title, sizeof(info.host_title), "%016llx", (unsigned long long)pid);
	snprintf(info.profile, sizeof(info.profile), "%s",
		 pid == 0x0100c3601518c000ULL ? "civ7" : pid == 0x0400c3f00006e000ULL ? "mkw" : "generic");
	proc_core_mask = get_info(InfoType_CoreMask, self, 0);
	if (!proc_core_mask)
		proc_core_mask = 0x3f;   /* conservative 6-core Switch 2 application mask */
	core_count = 0;
	for (int c = 0; c < 8; c++)
		if (proc_core_mask & (1ULL << c))
			core_ids[core_count++] = c;
	info.cores = core_count > 0 ? core_count : 6;
	/* Allow the main thread to float across all host-permitted cores. */
	svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, (u32)proc_core_mask);
	NX2_LOGI(RES, 2011, "CPU core mask %#llx (%d application cores enabled)",
		 (unsigned long long)proc_core_mask, info.cores);
	info.mem_total = get_info(InfoType_TotalMemorySize, self, 0);
	u64 used = get_info(InfoType_UsedMemorySize, self, 0);
	info.sysres_total = get_info(InfoType_SystemResourceSizeTotal, self, 0);
	/* guest data always comes from the heap (no svcMapPhysicalMemory in
	 * the host game process): what the heap has left, less a reserve for the
	 * host side (console, sockets, the platform's own allocations) */
	(void)used;
	info.data_anywhere = 1;
	u64 hf = heapGetFreeSize();
	mem_budget = hf > (256ULL << 20) ? hf - (256ULL << 20) : 0;
	info.mem_avail_at_start = mem_budget;
	st.mem_free = mem_budget;
	if (mem_budget >= 6 * GiB) {
		emergency.base = aligned_alloc(NX2H_PAGE, STAGE_BYTES);
		NX2_LOGI(MEM, 3042, "image reserve %u MiB", emergency.base ? STAGE_BYTES >> 20 : 0U);
		/* nothing is in use yet: the only moment for a block this large */
		for (u64 len = (mem_budget - HOST_PART) & ~(TWO_MIB - 1); len >= GiB && !guest_block; len -= 512ULL << 20)
			if ((guest_block = aligned_alloc(65536, len + TWO_MIB)))
				nx2_extents_init(&guest, ((u64)guest_block + TWO_MIB - 1) & ~(TWO_MIB - 1), len);
		NX2_LOGI(MEM, 3070, "guest memory: %llu MiB in one block", (unsigned long long)(guest.len >> 20));
	}

	NX2_OP(BOOT, 2202, "nx2h_init: alias region");
	/* data window: the alias region is the game's process' and unused by
	 * libnx; take up to 64 GiB of it */
	u64 alias = get_info(InfoType_AliasRegionAddress, self, 0), alias_sz = get_info(InfoType_AliasRegionSize, self, 0);
	u64 dsz = alias_sz > 2 * GiB ? alias_sz - 2 * GiB : alias_sz / 2;
	if (dsz > 64 * GiB)
		dsz = 64 * GiB;
	info.data_lo = alias + GiB;
	info.data_hi = info.data_lo + dsz;

	/* image window: code memory address space, reserved from libnx */
	NX2_OP(BOOT, 2203, "nx2h_init: virtmemFindCodeMemory");
	virtmemLock();
	void *im = NULL;
	u64 isz;
	/* every library takes ~4-5 MiB of this window (2 MiB pieces for its RW
	 * backing plus veneer slack): 16 GiB held ~3300, a Plasma session alone
	 * needs ~2000 (sandbox 0.5.0, 8 GiB: full after 1658). 64 GiB if the
	 * process' address space has it; RO's table (4096 images) is the limit. */
	for (isz = 64 * GiB; isz >= GiB && !im; isz /= 2)
		im = virtmemFindCodeMemory(isz, 0x10000);
	if (im) {
		isz *= 2;   /* the loop halved once after finding */
		virtmemAddReservation(im, isz);
		/* More of it for huge reservations: a sandbox of the browser keeps
		 * 8 GiB, and every SVG picture has one while it loads. libnx leaves
		 * out the alias and heap regions without counting its attempts, so
		 * ask only for the size that was found once. */
		for (int i = 0; i < 2 && isz == 64 * GiB; i++) {
			void *more = virtmemFindCodeMemory(isz, 0x10000);
			if (!more || !virtmemAddReservation(more, isz))
				break;
			info.huge_lo[i] = (u64)more;
			info.huge_hi[i] = (u64)more + isz;
		}
	}
	virtmemUnlock();
	if (!im)
		return NX2H_ENOSPACE;
	info.image_lo = (u64)im;
	info.image_hi = (u64)im + isz;
	info.max_image_maps = 4096;

	NX2_OP(BOOT, 2204, "nx2h_init: ldr:ro override (image window %#llx, %llu GiB, huge ones %#llx %#llx)",
	       (unsigned long long)info.image_lo, (unsigned long long)((info.image_hi - info.image_lo) >> 30),
	       (unsigned long long)info.huge_lo[0], (unsigned long long)info.huge_lo[1]);
	Handle s = smGetServiceOverride(smEncodeName("ldr:ro"));
	if (s != INVALID_HANDLE) {
		serviceCreate(&ro, s);
		ro.own_handle = 0;   /* hbloader's session: never closed here */
		ro_ok = 1;
	}
	/* conservative A78C capabilities, the same as host/sim (no CPUID: EL0
	 * reads of ID registers would end the process) */
	info.hwcap = (1 << 0) | (1 << 1) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 6) | (1 << 7) | (1 << 8) |
		     (1 << 9) | (1 << 10) | (1 << 12) | (1 << 15) | (1 << 16) | (1 << 20);
	info.hwcap2 = 0;
	return ro_ok ? 0 : NX2H_EINVAL;
}

/* libounce uses mimalloc. newlib's fake_heap can be empty even on MKW. */
static u64 heap_start(void)
{
	return envHasHeapOverride() ? (u64)envGetHeapOverrideAddr() : (u64)fake_heap_start;
}

static u64 heap_end(void)
{
	return envHasHeapOverride() ? heap_start() + envGetHeapOverrideSize() : (u64)fake_heap_end;
}

void nx2h_log_heap(void)
{
	NX2_LOGI(MEM, 3050, "heap %p-%p (%llu MiB), malloc total %llu MiB free %llu MiB, override %d; unclaimed memory %llu MiB "
		 "-> guest data from %s", (void *)heap_start(), (void *)heap_end(),
		 (unsigned long long)((heap_end() - heap_start()) >> 20),
		 (unsigned long long)(heapGetTotalSize() >> 20), (unsigned long long)(heapGetFreeSize() >> 20),
		 envHasHeapOverride(), (unsigned long long)(mem_budget >> 20),
		 info.data_anywhere ? "the heap" : "svcMapPhysicalMemory");
}

const struct nx2h_info *nx2h_info(void) { return &info; }

void nx2h_stats(struct nx2h_stats *out)
{
	mutexLock(&lock);
	st.sysres_used = get_info(InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
	if (st.sysres_used > st.sysres_peak)
		st.sysres_peak = st.sysres_used;
	*out = st;
	mutexUnlock(&lock);
	/* Pool growth also reads stats. Bound allocator walks on the clone path. */
	static uint64_t next_sample, last_free;
	uint64_t now = nx2h_monotonic_ns();
	uint64_t next = __atomic_load_n(&next_sample, __ATOMIC_RELAXED);
	if (now >= next && __atomic_compare_exchange_n(&next_sample, &next, now + 100000000ULL, 0,
						     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		__atomic_store_n(&last_free, heapGetFreeSize(), __ATOMIC_RELAXED);
	uint64_t free_heap = __atomic_load_n(&last_free, __ATOMIC_RELAXED);
	free_heap += __atomic_load_n(&guest.free, __ATOMIC_RELAXED);
	if (out->mem_free > free_heap)
		out->mem_free = free_heap;
}

void nx2h_report(const char *why)
{
	struct nx2h_stats s;
	nx2h_stats(&s);
	u64 used = get_info(InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
	if (guest.len) {
		mutexLock(&lock);
		u64 gf = guest.free, gl = nx2_extents_largest(&guest);
		int gn = guest.n;
		mutexUnlock(&lock);
		NX2_LOGI(MEM, 3071, "%s: guest memory %llu/%llu MiB free in %d pieces, largest %llu MiB; heap beside it %llu MiB free",
			 why, (unsigned long long)(gf >> 20), (unsigned long long)(guest.len >> 20), gn,
			 (unsigned long long)(gl >> 20), (unsigned long long)(heapGetFreeSize() >> 20));
	}
	NX2_LOGI(RES, 2000, "%s: title=%s process memory %llu/%llu MiB, NX2PC data+images %llu MiB, sysres %llu/%llu KiB "
		 "(peak %llu), images %d (peak %d), threads %d (peak %d), fail enomem=%llu eres=%llu elimit=%llu",
		 why, info.host_title, (unsigned long long)(used >> 20), (unsigned long long)(info.mem_total >> 20),
		 (unsigned long long)(s.mem_used >> 20), (unsigned long long)(s.sysres_used >> 10),
		 (unsigned long long)(info.sysres_total >> 10), (unsigned long long)(s.sysres_peak >> 10), s.image_maps,
		 s.image_maps_peak, s.threads, s.threads_peak, (unsigned long long)s.failures_enomem,
		 (unsigned long long)s.failures_eresource, (unsigned long long)s.failures_elimit);
}

void nx2h_report_limits(void) { log_limits(); }

/* The kernel's resource pool of the process (KSystemResource) also holds the
 * memory blocks and page tables that every IPC call with mapped buffers
 * needs - the fs reads and writes of the disk and of the diagnostics log.
 * 0.4.1 under Civ VII (2048 KiB) used it up to 2040 KiB with KDE programs:
 * then SD card reads and writes failed (EIO), ext4 aborted its journal and
 * KDE's System Settings hung. New code images, threads and protection changes
 * are refused (as if the kernel had refused them) while less than a reserve
 * is left: a program may fail to load a library, the disk keeps working. */
static uint64_t sysres_reserve(void)
{
	/* an IPC call needs at most one or two 4 KiB pages of the pool (memory
	 * block objects); 64 KiB = 16 pages leave room for the disk, log and
	 * network threads at once. Civ VII: 64 of 2048 KiB, MKW: 1 MiB. */
	uint64_t r = info.sysres_total / 32;
	if (r < (64ULL << 10))
		r = 64ULL << 10;
	if (r > (1ULL << 20))
		r = 1ULL << 20;
	return r;
}

static int sysres_guard(uint64_t need, uint64_t reserve, const char *what)
{
	static unsigned refused;
	if (!info.sysres_total)
		return 0;
	u64 used = get_info(InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
	if (used + need + reserve <= info.sysres_total)
		return 0;
	mutexLock(&lock);
	st.failures_eresource++;
	if (used > st.sysres_peak)
		st.sysres_peak = used;
	unsigned n = ++refused;
	mutexUnlock(&lock);
	if (n == 1 || n % 50 == 0)
		NX2_LOGW(RES, 2020, "system resource %llu/%llu KiB: %s refused (%u so far), %llu KiB stay reserved "
			 "for the SD card", (unsigned long long)(used >> 10), (unsigned long long)(info.sysres_total >> 10),
			 what, n, (unsigned long long)(reserve >> 10));
	return NX2H_ERESOURCE;
}

static int charge(int64_t bytes)
{
	if (bytes > 0 && st.mem_used + (uint64_t)bytes > mem_budget) {
		st.failures_enomem++;
		return NX2H_ENOMEM;
	}
	st.mem_used = (uint64_t)((int64_t)st.mem_used + bytes);
	st.mem_free = mem_budget - st.mem_used;
	if (st.mem_peak < st.mem_used)
		st.mem_peak = st.mem_used;
	return 0;
}

/* ---- the heap ----
 * 0.1.0 replaced libounce's __libnx_initheap to cut the loader's heap down
 * before main(); the first console start crashed before anything was shown,
 * and that code ran before any diagnostics could. Since 0.1.1 the heap is
 * libounce's, unchanged. When the process has too little unclaimed memory
 * for svcMapPhysicalMemory, the guest's data comes from the heap instead
 * (info.data_anywhere: the host chooses the address). */

#define MAX_HEAP_DATA 16384
static struct { u64 addr, len; } heap_data[MAX_HEAP_DATA];
static int heap_data_n;
static struct nx2h_hold *holds;

static int heap_data_find(u64 addr)
{
	for (int i = 0; i < heap_data_n; i++)
		if (heap_data[i].addr == addr)
			return i;
	return -1;
}

/* Is all of [a, a + len) memory that may be written? A page that still has
 * the rights of an earlier use ends the host program at the first write,
 * without a message (sessions 56 and 61 ended while a program loaded). Says
 * what is wrong and tries to set it right. */
static int guest_plain(u64 a, u64 len)
{
	for (int round = 0; round < 2; round++) {
		int bad = 0;
		for (u64 p = a; p < a + len;) {
			MemoryInfo mi = { 0 };
			u32 pi;
			if (R_FAILED(svcQueryMemory(&mi, &pi, p)) || mi.addr + mi.size <= p)
				return 0;
			if ((mi.type & MemState_Type) != MemType_Heap || mi.perm != Perm_Rw || (mi.attr & ~MemAttr_IsDeviceMapped)) {
				bad = 1;
				u64 lo = mi.addr > a ? mi.addr : a, hi = mi.addr + mi.size < a + len ? mi.addr + mi.size : a + len;
				NX2_LOGE(MEM, 3074, "guest memory %#llx+%llu KiB%s: %#llx+%llu KiB is type %#x attr %#x perm %#x",
					 (unsigned long long)a, (unsigned long long)(len >> 10), round ? " still" : "",
					 (unsigned long long)lo, (unsigned long long)((hi - lo) >> 10), mi.type, mi.attr, mi.perm);
				nx2diag_flush(1);
				if (!round && (mi.type & MemState_Type) == MemType_Heap)
					svcSetMemoryPermission((void *)lo, hi - lo, Perm_Rw);
			}
			p = mi.addr + mi.size;
		}
		if (!bad)
			return 1;
	}
	return 0;
}

/* The block is full: the memory beside it lends some, but keeps HOST_FLOOR.
 * A browser page once took the very last of it (Switch 2, session 14), and
 * the next to ask in vain could have been the GPU driver. Counting what is
 * free takes a walk through the heap: every 20 ms, or when it gets close. */
#define HOST_FLOOR (256ULL << 20)
static int heap_spare(uint64_t len)
{
	static Mutex m;
	static uint64_t counted, left;
	mutexLock(&m);
	uint64_t now = nx2h_monotonic_ns();
	if (now - counted > 20000000ULL || left < len + HOST_FLOOR) {
		left = heapGetFreeSize();
		counted = now;
	}
	int ok = left >= len + HOST_FLOOR;
	if (ok)
		left -= len;
	mutexUnlock(&m);
	return ok;
}

/* Memory for the guest: from its block, from the heap when that is full.
 * Programs want their large areas at a multiple of 1 MiB (malloc chunks,
 * JavaScript's heap) and would otherwise map, look and map again. */
static void *guest_pick(uint64_t len, uint64_t align, int pid)
{
	for (int tries = 0; tries < 8; tries++) {
		mutexLock(&lock);
		u64 a = nx2_extents_pick(&guest, len, align, pid < 0 ? NULL : holds, pid);
		mutexUnlock(&lock);
		if (!a)
			break;
		if (guest_plain(a, len))
			return (void *)a;
		/* the piece stays taken: nobody must ever write to it */
	}
	return !guest.len || heap_spare(len) ? aligned_alloc(NX2H_PAGE, len) : NULL;
}

static void *guest_take(uint64_t len, uint64_t align)
{
	return guest_pick(len, align, -1);   /* no visible data address */
}

/* lock held for a piece of the block (free() takes a lock of its own) */
static void guest_give_locked(void *p, uint64_t len)
{
	if (!nx2_extents_has(&guest, (u64)p))
		free(p);
	else if (nx2_extents_give(&guest, (u64)p, len))
		NX2_LOGE(MEM, 3072, "guest memory %p+%#llx not taken back", p, (unsigned long long)len);
}

static void guest_give(void *p, uint64_t len)
{
	mutexLock(&lock);
	guest_give_locked(p, len);
	mutexUnlock(&lock);
}

/* ---- data ---- */
int nx2h_data_map(uint64_t *addr, uint64_t len)
{
	return *addr ? NX2H_EINVAL : nx2h_data_map_private(addr, len, 0);
}

int nx2h_data_map_private(uint64_t *addr, uint64_t len, int pid)
{
	if (!len || (len | *addr) % NX2H_PAGE)
		return NX2H_EINVAL;
	if (info.data_anywhere) {
		/* data_anywhere: page-aligned heap memory */
		mutexLock(&lock);
		int crc = heap_data_n >= MAX_HEAP_DATA ? NX2H_ENOMEM : charge((int64_t)len);
		if (!crc && *addr && nx2_extents_claim(&guest, *addr, len)) {
			/* The former extent has another user. Never touch its permissions. */
			charge(-(int64_t)len);
			crc = NX2H_ENOSPACE;
		}
		mutexUnlock(&lock);
		if (crc)
			return crc;
		void *p = *addr ? (void *)*addr :
			guest_pick(len, len >= NX2_EXTENTS_LARGE ? NX2_EXTENTS_LARGE : NX2H_PAGE, pid);
		if (*addr && !guest_plain(*addr, len))
			p = NULL;   /* quarantine as in guest_pick */
		mutexLock(&lock);
		if (!p || heap_data_n >= MAX_HEAP_DATA) {
			charge(-(int64_t)len);
			st.failures_enomem++;
			if (p)
				guest_give_locked(p, len);
			u64 largest = nx2_extents_largest(&guest);
			mutexUnlock(&lock);
			NX2_LOGW(MEM, 3073, "no %llu KiB of guest memory (%llu MiB free, largest piece %llu MiB)",
				 (unsigned long long)(len >> 10), (unsigned long long)(guest.free >> 20),
				 (unsigned long long)(largest >> 20));
			return NX2H_ENOMEM;
		}
		heap_data[heap_data_n].addr = (u64)p;
		heap_data[heap_data_n].len = len;
		heap_data_n++;
		st.data_maps++;
		st.data_bytes += len;
		mutexUnlock(&lock);
		nx2flight(NX2F_DATA, 0, nx2flight_range((u64)p, len));
		memset(p, 0, len);
		*addr = (u64)p;
		return 0;
	}
	/* a fixed address would need svcMapPhysicalMemory, which the host
	 * process may not call */
	return NX2H_EINVAL;
}

/* Horizon returns 0xd401 (KernelError_InvalidCurrentMemory) if a single
 * svcSetMemoryPermission spans sub-blocks with mixed permissions (e.g. a
 * stack block whose guard page was set to Perm_None). Walk [addr, addr+len)
 * per MemoryInfo segment so every modifiable Heap sub-block is updated cleanly. */
static Result set_perm_range(u64 addr, u64 len, u32 perm)
{
	Result rc = svcSetMemoryPermission((void *)addr, len, perm);
	if (R_SUCCEEDED(rc) || rc != 0xd401)
		return rc;
	u64 end = addr + len;
	Result last_err = 0;
	for (u64 cur = addr; cur < end;) {
		MemoryInfo mi = { 0 };
		u32 pi = 0;
		Result qrc = svcQueryMemory(&mi, &pi, cur);
		if (R_FAILED(qrc) || !mi.size) {
			last_err = qrc ? qrc : 0xd401;
			break;
		}
		u64 seg_end = mi.addr + mi.size;
		if (mi.addr > cur || seg_end <= cur)
			return 0xd401;
		if (seg_end > end)
			seg_end = end;
		u64 seg_len = seg_end - cur;
		if ((mi.type & MemState_Type) == MemType_Heap &&
		    !(mi.attr & (MemAttr_IsBorrowed | MemAttr_IsIpcMapped | MemAttr_IsDeviceMapped | MemAttr_IsPermissionLocked)) &&
		    mi.perm != perm) {
			Result pr = svcSetMemoryPermission((void *)cur, seg_len, perm);
			if (R_FAILED(pr))
				last_err = pr;
		} else if (mi.perm != perm || (mi.type & MemState_Type) != MemType_Heap ||
			   (mi.attr & (MemAttr_IsBorrowed | MemAttr_IsIpcMapped | MemAttr_IsDeviceMapped))) {
			last_err = 0xd401;
		}
		cur = seg_end;
	}
	return last_err;
}

int nx2h_data_protect(uint64_t addr, uint64_t len, int prot)
{
	if (prot & NX2H_PROT_X)
		return NX2H_EINVAL;
	/* splits memory blocks: half the reserve must stay */
	int g = sysres_guard(4096, sysres_reserve() / 2, "protection change");
	if (g)
		return g;
	u32 perm = (prot & NX2H_PROT_W) ? Perm_Rw : (prot & NX2H_PROT_R) ? Perm_R : Perm_None;
	nx2flight(NX2F_PROT, prot, nx2flight_range(addr, len));
	Result rc = set_perm_range(addr, len, perm);
	nx2flight(NX2F_PROTECTED, 0, rc);
	if (R_FAILED(rc))
		NX2_LOGE(MEM, 3075, "protect addr=%#llx len=%#llx prot=%d rc=%#x",
			 (unsigned long long)addr, (unsigned long long)len, prot, rc);
	return map_rc(rc);
}

static int data_release(uint64_t addr, uint64_t len, struct nx2h_hold *h, int pid)
{
	mutexLock(&lock);
	int hi = heap_data_find(addr);
	if (hi >= 0) {
		u64 l = heap_data[hi].len;
		/* An aligned_alloc fallback cannot be reserved in the extent table. */
		if (h && (l != len || !nx2_extents_has(&guest, addr))) {
			mutexUnlock(&lock);
			return NX2H_EINVAL;
		}
		nx2flight(NX2F_DATAFREE, 0, nx2flight_range(addr, l));
		Result pr = set_perm_range(addr, l, Perm_Rw);
		if (R_FAILED(pr)) {
			/* Remain accounted and owned for the final recovery pass. */
			mutexUnlock(&lock);
			NX2_LOGE(MEM, 3052, "RW restore deferred for %#llx+%#llx (%#x)",
				 (unsigned long long)addr, (unsigned long long)l, pr);
			return map_rc(pr);
		}
		if (h) {
			*h = (struct nx2h_hold){addr, len, pid, holds};
			holds = h;
		}
		heap_data[hi] = heap_data[--heap_data_n];
		st.data_maps--;
		st.data_bytes -= l;
		charge(-(int64_t)l);
		guest_give_locked((void *)addr, l);
		mutexUnlock(&lock);
		(void)len;
		return 0;
	}
	mutexUnlock(&lock);
	return NX2H_EINVAL;   /* not a heap block: nothing else is ever mapped */
}

int nx2h_data_unmap(uint64_t addr, uint64_t len)
{
	return data_release(addr, len, NULL, 0);
}

int nx2h_data_discard(struct nx2h_hold *h, uint64_t addr, uint64_t len, int pid)
{
	return data_release(addr, len, h, pid);
}

void nx2h_data_forget(struct nx2h_hold *h)
{
	mutexLock(&lock);
	nx2_hold_remove(&holds, h);
	mutexUnlock(&lock);
}

/* ---- images ---- */
/* staging pages come from the heap (RO maps heap pages); the heap limits them */
void *nx2h_stage_alloc(uint64_t len)
{
	if (!len || len % NX2H_PAGE || len > INT64_MAX)
		return NULL;
	mutexLock(&lock);
	int rc = charge((int64_t)len);
	mutexUnlock(&lock);
	if (rc)
		return NULL;
	void *p = guest_take(len, NX2H_PAGE);
	nx2flight(NX2F_DATA, 1, nx2flight_range((u64)p, len));
	if (!p) {
		mutexLock(&lock);
		p = stage_take(&emergency, len);
		if (!p) {
			charge(-(int64_t)len);
			st.failures_enomem++;
		}
		mutexUnlock(&lock);
		if (!p)
			NX2_LOGW(MEM, 3041, "no %llu KiB image extent (heap free %llu MiB)",
				 (unsigned long long)(len >> 10), (unsigned long long)(heapGetFreeSize() >> 20));
		else
			NX2_LOGD(MEM, 3043, "image reserve supplied %llu KiB", (unsigned long long)(len >> 10));
	}
	return p;
}

void nx2h_stage_free(void *p, uint64_t len)
{
	if (!p)
		return;
	mutexLock(&lock);
	nx2flight(NX2F_DATAFREE, 1, nx2flight_range((u64)p, len));
	int retained = stage_return(&emergency, p, len);
	if (retained >= 0)
		charge(-(int64_t)len);
	mutexUnlock(&lock);
	if (!retained)
		guest_give(p, len);
}

int nx2h_image_find(uint64_t len, uint64_t *addr) { (void)len; (void)addr; return NX2H_ENOSPACE; }

/* A rejected map may be retried from a fresh copy only if no part of the
 * image was installed and the entire original is still ordinary RW heap.
 * Never repair permissions or read a borrowed page on this path. */
static int image_can_restage(u64 dst, u64 src, u64 len)
{
	MemoryInfo mi;
	u32 pi, attrs = 0;
	if (!len || dst + len < dst || src + len < src ||
	    R_FAILED(svcQueryMemory(&mi, &pi, dst)) || (mi.type & MemState_Type) != MemType_Unmapped ||
	    mi.addr > dst || mi.addr + mi.size < dst + len)
		return 0;
	for (u64 p = src; p < src + len; p = mi.addr + mi.size) {
		if (R_FAILED(svcQueryMemory(&mi, &pi, p)) || mi.addr > p || mi.addr + mi.size <= p ||
		    (mi.type & MemState_Type) != MemType_Heap || mi.perm != Perm_Rw || (mi.attr & ~MemAttr_IsDeviceMapped))
			return 0;
		attrs |= mi.attr;
	}
	NX2_LOGW(CODE, 4122, "rejected image: target free, stage RW attr=%#x", attrs);
	return 1;
}

int nx2h_image_map(uint64_t dst, void *stage, uint64_t len, const struct nx2h_range *r, int count)
{
	if (!ro_ok || count > 32)
		return NX2H_EINVAL;
	/* page tables of the image (one per 2 MiB) and of its staging pages,
	 * memory blocks */
	int g = sysres_guard(16384 + ((len + (2ULL << 20) - 1) >> 21) * 2 * 4096, sysres_reserve(), "code image");
	if (g)
		return g;
	RoImageRange rr[32];
	for (int i = 0; i < count; i++) {
		if ((r[i].prot & NX2H_PROT_W) && (r[i].prot & NX2H_PROT_X))
			return NX2H_EINVAL;
		rr[i].offset = r[i].offset;
		rr[i].size = r[i].size;
		rr[i].permission = (r[i].prot & NX2H_PROT_X) ? Perm_Rx : (r[i].prot & NX2H_PROT_W) ? Perm_Rw : Perm_R;
		rr[i].reserved = 0;
	}
	armDCacheFlush(stage, len);
	const struct { u64 pid, dst, src, size, count; } in = { 0, dst, (u64)stage, len, (u64)count };
	nx2flight(NX2F_MAP, count, nx2flight_range(dst, len));
	Result rc = serviceDispatchIn(&ro, RO_MAP_JIT_IMAGE, in,
				      .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
				      .buffers = { { rr, (size_t)count * sizeof(rr[0]) } }, .in_send_pid = true);
	nx2flight(NX2F_MAPPED, 0, rc);
	if (R_FAILED(rc)) {
		mutexLock(&lock);
		if (rc == 0xce01)
			st.failures_eresource++;
		mutexUnlock(&lock);
		NX2_LOGW(CODE, 4120, "RO MapJitImage dst=%#llx stage=%p len=%#llx ranges=%d rc=%#x",
			 (unsigned long long)dst, stage, (unsigned long long)len, count, rc);
		if (rc == 0xd401 && image_can_restage(dst, (u64)stage, len))
			return NX2H_EAGAIN;
		return map_rc(rc) == NX2H_EINVAL ? NX2H_EMAPS : map_rc(rc);
	}
	armICacheInvalidate((void *)dst, len);
	mutexLock(&lock);
	if (++st.image_maps > st.image_maps_peak)
		st.image_maps_peak = st.image_maps;
	mutexUnlock(&lock);
	return 0;
}

int nx2h_image_unmap(uint64_t dst, void *stage, uint64_t len)
{
	const struct { u64 pid, dst, src, size; } in = { 0, dst, (u64)stage, len };
	nx2flight(NX2F_UNMAP, 0, nx2flight_range(dst, len));
	Result rc = serviceDispatchIn(&ro, RO_UNMAP_JIT_CODE, in, .in_send_pid = true);
	nx2flight(NX2F_UNMAPPED, 0, rc);
	if (R_FAILED(rc))
		NX2_LOGE(CODE, 4121, "RO UnmapJitCode dst=%#llx stage=%p len=%#llx rc=%#x",
			 (unsigned long long)dst, stage, (unsigned long long)len, rc);
	if (R_SUCCEEDED(rc)) {
		mutexLock(&lock);
		st.image_maps--;
		mutexUnlock(&lock);
	}
	return map_rc(rc);
}

int nx2h_image_write(uint64_t dst, const void *bytes, uint64_t len)
{
	RoCodeWrite w = { dst, (u32)len, 0 };
	const struct { u64 pid, count; } in = { 0, 1 };
	Result rc = serviceDispatchIn(&ro, RO_WRITE_CODE, in,
				      .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
							SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
				      .buffers = { { &w, sizeof(w) }, { bytes, len } }, .in_send_pid = true);
	if (R_SUCCEEDED(rc))
		armICacheInvalidate((void *)dst, len);
	return map_rc(rc);
}

void nx2h_icache_sync(uint64_t addr, uint64_t len) { armICacheInvalidate((void *)addr, len); }

/* ---- threads ---- */
#define TSTART_MAGIC 0x4e58325448524431ULL   /* "NX2THRD1" */
struct tstart { uint64_t magic; Thread t; void (*fn)(void *); void *arg; int prio; volatile int boosted; };

/* every thread of nx2h_thread_create, for nx2h_threads_cpu (lock) */
#define ALL_THREADS 256
static struct tstart *all_threads[ALL_THREADS];

static void list_thread(struct tstart *s, int add)
{
	for (int i = 0; i < ALL_THREADS; i++)
		if (all_threads[i] == (add ? NULL : s)) {
			all_threads[i] = add ? s : NULL;
			return;
		}
}

/* The identity nx2h_thread_create hands out must be what nx2h_thread_self
 * says inside that thread: LKL stores the first as a kernel thread's owner
 * (lkl_cpu_change_owner on every switch) and compares it with the second
 * (lkl_cpu_put). 0.2.2 returned the start block from create and the TLS
 * address from self, and every console start ended right after the kernel
 * came up: "kernel bug: lkl_cpu_put: unbalanced put?" (Civ VII and MKW,
 * 21.01 console clock). Threads not made here (main, libnx's) keep their
 * TLS address, which no create ever returns. */
static __thread uint64_t self_id;

/* ---- who gets the CPU ----
 * Horizon takes a core away from a thread only for one of a higher priority.
 * Threads of the same priority run until they wait: with every thread at 44,
 * twelve computing ones on the six cores stopped the desktop for 5.6 s
 * (session 60). Priority 59, where the kernel is said to go round, helped
 * little (0.4 s). So there are steps, and rt/proc/turns.c moves threads
 * between the last three:
 *   43  what watches: turns.c, the flight recorder
 *   44  compositor, sound, Linux' kernel, this program
 *   50  a program that waits now and then, as everything with a window does
 *   58  one that only computes and has its turn, 59 one that waits for it */
#define PRIO_WATCH 0x2B
#define PRIO_URGENT 0x2C
#define PRIO_NORMAL 0x32
#define PRIO_TURN 0x3A
#define PRIO_LAST 0x3B
static volatile int prio_normal = PRIO_NORMAL;

/* development: 44 is how it was up to session 56, without turns */
void nx2h_set_normal_priority(int prio)
{
	prio_normal = prio == PRIO_URGENT ? PRIO_URGENT : PRIO_NORMAL;
	NX2_LOGI(THREAD, 5015, "guest programs run at priority %d, %d is urgent", prio_normal, PRIO_URGENT);
}

void nx2h_thread_class(int urgent)
{
	struct tstart *s = (struct tstart *)(uintptr_t)self_id;
	int want = urgent == 2 ? PRIO_WATCH : urgent ? PRIO_URGENT : prio_normal;
	if (!s || (s->prio == want && !s->boosted))
		return;
	s->boosted = 0;
	s->prio = want;
	Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)want);
	static volatile int said;
	if (R_FAILED(rc) && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
		NX2_LOGW(THREAD, 5016, "svcSetThreadPriority(%d): %#x", want, rc);
}

/* From another thread, which knows that t still runs (turns.c). */
void nx2h_thread_turn(nx2h_thread_t t, int turn)
{
	struct tstart *s = (struct tstart *)(uintptr_t)t;
	int want = turn ? PRIO_TURN : PRIO_LAST;
	if (!s || s->magic != TSTART_MAGIC || s->prio < PRIO_NORMAL || s->prio == want)
		return;
	s->boosted = 0;              /* or nobody could lift it in its next system call */
	s->prio = want;
	svcSetThreadPriority(s->t.handle, (u32)want);
}

/* libounce gives the threads of pthread_create the last priority and the
 * process' one default core: those of the GPU driver, which the compositor
 * waits for, got neither a turn nor another core while programs computed. */
Result __real_threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack_mem, size_t stack_sz, int prio, int cpuid);
Result __wrap_threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack_mem, size_t stack_sz, int prio, int cpuid)
{
	Result rc = __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio > PRIO_URGENT ? PRIO_URGENT : prio, cpuid);
	if (R_SUCCEEDED(rc) && cpuid == -2 && proc_core_mask)
		svcSetThreadCoreMask(t->handle, core_count > 0 ? core_ids[__atomic_fetch_add(&core_rr, 1, __ATOMIC_RELAXED) % (unsigned)core_count] : -1,
				     (u32)proc_core_mask);
	return rc;
}

/* The owner of the kernel's lock may have lost its core to others of its
 * priority. The flag comes last: at worst the owner keeps the priority until
 * its next system call. */
void nx2h_thread_boost(nx2h_thread_t t)
{
	struct tstart *s = (struct tstart *)(uintptr_t)t;
	if (!s || s->magic != TSTART_MAGIC || s->prio == PRIO_URGENT || s->boosted)
		return;
	svcSetThreadPriority(s->t.handle, PRIO_URGENT);
	s->boosted = 1;
}

void nx2h_thread_settle(void)
{
	struct tstart *s = (struct tstart *)(uintptr_t)self_id;
	if (s && __builtin_expect(s->boosted, 0)) {
		s->boosted = 0;
		svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)s->prio);
	}
}

/* Threads of nx2h_thread_create that are still running (started, function
 * not yet returned). After a fatal error main returns to hbloader only when
 * this is 0: hbloader unmaps the NRO, and a thread that wakes up later would
 * run unmapped code and kill the host game after the "controlled" exit. */
static volatile uint32_t running_threads;

/* fatal quarantine: a thread of ours that waits, sleeps or yields after a
 * fatal error leaves at once (whatever it holds is abandoned with LKL) */
static inline void quarantine(void)
{
	if (__builtin_expect(__atomic_load_n(&fatal_shutdown_flag, __ATOMIC_ACQUIRE), 0) && self_id) {
		nx2h_thread_exit();
	}
}

static void tentry(void *p)
{
	struct tstart *s = p;
	self_id = (uint64_t)(uintptr_t)s;
	nx2flight(NX2F_THREAD, 1, (uint64_t)(uintptr_t)s->fn);
	s->fn(s->arg);
	nx2flight(NX2F_THREAD, 0, (uint64_t)(uintptr_t)s->fn);
	nx2h_gpu_thread_fini();
	nx2_worker_leave(&self_id, &running_threads);
}

int nx2h_running_threads(void) { return (int)__atomic_load_n(&running_threads, __ATOMIC_ACQUIRE); }

static void wait_ms(int ms) { svcSleepThread((int64_t)ms * 1000000); }

int nx2h_quiesce_threads(int timeout_ms)
{
	return nx2_wait_workers(timeout_ms, nx2h_running_threads, wait_ms);
}

/* Set by main.c while Linux and the GPU driver may run. */
static volatile int runtime_on;
void nx2h_runtime(int on) { __atomic_store_n(&runtime_on, on, __ATOMIC_RELEASE); }

/* After a fatal error, on the main thread: every thread of ours leaves at
 * its next wait, a blocked one within a second. Once the last one has gone
 * nothing runs in guest code or in the kernel any more, and what they left
 * behind can be given back: their handles and stacks, then the code images.
 * Returns 0 when nothing of it is left. */
int nx2h_emergency_release(void)
{
	if (nx2h_running_threads() || !mutexTryLock(&lock))
		return -1;
	int left = 0, closed = 0;
	for (int i = 0; i < ALL_THREADS; i++) {
		struct tstart *s = all_threads[i];
		if (!s)
			continue;
		/* it has left our code, the kernel may need another moment */
		if (R_FAILED(waitSingleHandle(s->t.handle, 1000000000ULL)) || R_FAILED(threadClose(&s->t))) {
			left++;
			continue;
		}
		all_threads[i] = NULL;
		s->magic = 0;
		st.threads--;
		closed++;
	}
	Result rc = 0;
	u64 unmapped = 0;
	if (!left && st.image_maps && ro_ok) {
		const struct { u64 pid; } in = { 0 };
		rc = serviceDispatchInOut(&ro, RO_RELEASE_JIT_CODE, in, unmapped, .in_send_pid = true);
		if (R_SUCCEEDED(rc))
			st.image_maps = 0;
	}
	left += st.image_maps != 0;
	mutexUnlock(&lock);
	nx2diag_emergency("emergency release: %d threads closed, %d left, %llu images rc=%#x", closed, left,
			  (unsigned long long)unmapped, rc);
	return left;
}

int nx2h_emergency_handoff(void)
{
	int runtime_active = __atomic_load_n(&runtime_on, __ATOMIC_ACQUIRE);
	/* A fault may have interrupted a lock holder. An unavailable snapshot
	 * must not be interpreted as "everything released". */
	int workers = nx2h_running_threads(), images = -1, handles = -1;
	uint64_t data = 0;
	if (mutexTryLock(&lock)) {
		images = st.image_maps;
		handles = st.threads;
		data = st.data_maps;
		mutexUnlock(&lock);
	}
	int safe = nx2_emergency_handoff(workers, runtime_active, images, data, handles);
	nx2diag_emergency("emergency workers=%d runtime=%d images=%d data=%llu handles=%d handoff=%d",
			  workers, runtime_active, images, (unsigned long long)data, handles, safe);
	return safe;
}

int nx2h_thread_create(nx2h_thread_t *out, void (*fn)(void *), void *arg, void *stack, uint64_t size, int core)
{
	if (nx2h_fatal_requested())
		return NX2H_EIO;
	/* a thread's local storage page comes from the resource pool too;
	 * half the reserve, so kernel threads still get theirs first */
	int g = sysres_guard(4096, sysres_reserve() / 2, "thread");
	if (g)
		return g;
	struct tstart *s = calloc(1, sizeof(*s));
	if (!s)
		return NX2H_ENOMEM;
	s->magic = TSTART_MAGIC;
	s->fn = fn;
	s->arg = arg;
	int ideal = -2;
	if (core >= 0 && core < core_count)
		ideal = core_ids[core];
	else if (core_count > 0)
		ideal = core_ids[__atomic_fetch_add(&core_rr, 1, __ATOMIC_RELAXED) % (unsigned)core_count];
	s->prio = PRIO_URGENT;
	Result rc = threadCreate(&s->t, tentry, s, stack, size, PRIO_URGENT, ideal);
	int created = R_SUCCEEDED(rc);
	if (created && proc_core_mask) {
		Result mc = svcSetThreadCoreMask(s->t.handle, ideal >= 0 ? ideal : -1, (u32)proc_core_mask);
		if (R_FAILED(mc))
			NX2_LOGD(THREAD, 5012, "svcSetThreadCoreMask(ideal=%d, mask=%#x): %#x",
				 ideal, (unsigned)proc_core_mask, mc);
	}
	if (R_SUCCEEDED(rc)) {
		__atomic_fetch_add(&running_threads, 1, __ATOMIC_ACQ_REL);
		rc = threadStart(&s->t);
		if (R_FAILED(rc))
			__atomic_fetch_sub(&running_threads, 1, __ATOMIC_ACQ_REL);
	}
	if (R_FAILED(rc)) {
		mutexLock(&lock);
		if (rc == 0xce01) st.failures_eresource++;
		if (rc == 0x10801) st.failures_elimit++;
		mutexUnlock(&lock);
		NX2_LOGW(THREAD, 5010, "thread not created: %#x (%d threads)", rc, st.threads);
		if (created)
			threadClose(&s->t);
		free(s);
		return map_rc(rc);
	}
	mutexLock(&lock);
	if (++st.threads > st.threads_peak)
		st.threads_peak = st.threads;
	list_thread(s, 1);
	mutexUnlock(&lock);
	*out = (nx2h_thread_t)s;
	return 0;
}

void nx2h_thread_exit(void)
{
	nx2h_gpu_thread_fini();
	nx2_worker_leave(&self_id, &running_threads);
	threadExit();
}

int nx2h_thread_join(nx2h_thread_t t)
{
	/* Only threads made here, never the caller itself: LKL's halt joins
	 * the tid of the calling host thread (on POSIX EDEADLK, harmless);
	 * read as a start block, the TLS address of the main thread would
	 * have been closed and freed (0.2.2). */
	struct tstart *s = (struct tstart *)(uintptr_t)t;
	if (!t || t == nx2h_thread_self() || t == (nx2h_thread_t)(uintptr_t)armGetTls() || s->magic != TSTART_MAGIC) {
		NX2_LOGW(THREAD, 5011, "join of %#llx refused: not a thread of nx2h_thread_create or the caller itself",
			 (unsigned long long)t);
		return NX2H_EINVAL;
	}
	/* threadClose frees the stack: only after the thread has really ended */
	Result wr = threadWaitForExit(&s->t);
	if (R_FAILED(wr)) {
		NX2_LOGE(THREAD, 5013, "join of %#llx: waiting for its exit failed (%#x): stack and handle kept",
			 (unsigned long long)t, wr);
		return map_rc(wr);
	}
	mutexLock(&lock);
	list_thread(s, 0);
	mutexUnlock(&lock);
	Result cr = threadClose(&s->t);
	if (R_FAILED(cr)) {
		NX2_LOGW(THREAD, 5014, "join of %#llx: threadClose %#x, handle retained", (unsigned long long)t, cr);
		return map_rc(cr);
	}
	s->magic = 0;
	free(s);
	mutexLock(&lock);
	st.threads--;
	mutexUnlock(&lock);
	return 0;
}

nx2h_thread_t nx2h_thread_self(void) { return self_id ? self_id : (nx2h_thread_t)(uintptr_t)armGetTls(); }

/* CPU time of every thread made here: who uses the cores. Diagnostics. */
int nx2h_threads_cpu(struct nx2h_thread_cpu *out, int max)
{
	int n = 0;
	mutexLock(&lock);
	for (int i = 0; i < ALL_THREADS && n < max; i++) {
		struct tstart *s = all_threads[i];
		u64 ticks = 0;
		if (!s || R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, s->t.handle, (u64)-1)))
			continue;
		out[n++] = (struct nx2h_thread_cpu){ (nx2h_thread_t)(uintptr_t)s, (uint64_t)(uintptr_t)s->fn, armTicksToNs(ticks) };
	}
	mutexUnlock(&lock);
	return n;
}

/* NX2 worker threads plus the display thread. Keep per-thread baselines
 * so a disappearing process cannot subtract time from the others.
 * Per core: svcGetInfo(ThreadTickCount, thread, core) returns 0 for every
 * single core on Switch 2 (hardware session 89, "Cores % 0 0 0 0 0 0" under
 * load); only the total is counted. So each thread's time is booked to its
 * preferred core (svcGetThreadCoreMask): NX2 threads are created with one
 * preferred core each (threadCreate wrapper), and Horizon keeps them there
 * unless that core is busy. The per-core line is therefore an estimate. */
static int hud_cpu_sample(uint64_t now, int *per_core)
{
	static uint64_t last;
	static Handle id[ALL_THREADS + 1];
	static u64 prev[ALL_THREADS + 1];
	uint64_t elapsed = now - last;
	last = now;
	u64 busy = 0, core_busy[8] = { 0 };
	int valid = 1;
	for (int i = 0; i <= ALL_THREADS; i++) {
		Handle h = i == ALL_THREADS ? CUR_THREAD_HANDLE : all_threads[i] ? all_threads[i]->t.handle : 0;
		u64 ticks = 0;
		if (h && R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, TickCountInfo_Total))) {
			valid = 0;
			h = 0;
		}
		if (h && h == id[i] && ticks >= prev[i]) {
			u64 d = ticks - prev[i];
			busy += d;
			s32 ideal = -1;
			u64 mask = 0;
			if (per_core && d && R_SUCCEEDED(svcGetThreadCoreMask(&ideal, &mask, h)))
				for (int k = 0; k < core_count && k < 8; k++)
					if (core_ids[k] == ideal)
						core_busy[k] += d;
		}
		id[i] = h;
		prev[i] = ticks;
	}
	if (per_core)
		for (int k = 0; k < 8; k++)
			per_core[k] = -1;
	if (!valid || !elapsed || elapsed > 1500000000ULL)
		return -1;
	if (per_core)
		for (int k = 0; k < core_count && k < 8; k++) {
			double l = 100.0 * armTicksToNs(core_busy[k]) / elapsed;
			per_core[k] = l > 100 ? 100 : (int)(l + 0.5);
		}
	double load = 100.0 * armTicksToNs(busy) / elapsed / core_count;
	return load > 100 ? 100 : (int)(load + 0.5);
}

int nx2h_hud_cpu(uint64_t now, int *per_core)
{
	if (!core_count || !mutexTryLock(&lock))
		return -1;
	int result = hud_cpu_sample(now, per_core);
	mutexUnlock(&lock);
	return result;
}

uint64_t nx2h_thread_cpu_ns(nx2h_thread_t t)
{
	(void)t;
	u64 ticks = 0;
	svcGetInfo(&ticks, InfoType_ThreadTickCount, CUR_THREAD_HANDLE, (u64)-1);
	return armTicksToNs(ticks);
}

/* ---- the screen's refresh ----
 * A game may not open vi:m, vi:s or vi:u on Switch 2 (libounce,
 * default_window.c): viInitialize never came back, and with it every later
 * request to the service manager waited, the main thread's too (session
 * 52). VI2 offers no refresh event. So this is the screen's rate, 60 Hz,
 * from the system counter. */
void nx2h_vsync_wait(void)
{
	static u64 next;
	const u64 period = 16666667ULL;
	u64 now = nx2h_monotonic_ns();
	next += period;
	if (next < now || next > now + 2 * period)   /* first call, or late: start over */
		next = now + period;
	nx2h_sleep_ns(next - now);
}

void nx2h_vsync_close(void) {}

void nx2h_yield(void)
{
	quarantine();
	svcSleepThread(YieldType_ToAnyThread);
}
void nx2h_sleep_ns(uint64_t ns)
{
	quarantine();
	svcSleepThread((s64)ns);
	quarantine();
}

int nx2h_wait_on_address(volatile uint32_t *addr, uint32_t expected, int64_t timeout_ns)
{
	quarantine();
	Result rc = svcWaitForAddress((void *)addr, ArbitrationType_WaitIfEqual, (s32)expected, nx2_wait_slice(timeout_ns));
	quarantine();
	if (R_VALUE(rc) == KERNELRESULT(TimedOut) && timeout_ns >= 0)
		return NX2H_ETIMEDOUT;
	return 0;
}

int nx2h_wake_address(volatile uint32_t *addr, int count)
{
	svcSignalToAddress((void *)addr, SignalType_Signal, 0, count);
	return count;
}

int nx2h_tls_alloc(nx2h_tls_key *key, void (*destructor)(void *))
{
	s32 slot = threadTlsAlloc(destructor);
	if (slot < 0)
		return NX2H_ELIMIT;
	*key = slot;
	return 0;
}
void nx2h_tls_free(nx2h_tls_key key) { threadTlsFree(key); }
int nx2h_tls_set(nx2h_tls_key key, void *v) { threadTlsSet(key, v); return 0; }
void *nx2h_tls_get(nx2h_tls_key key) { return threadTlsGet(key); }

uint64_t nx2h_monotonic_ns(void) { return armTicksToNs(armGetSystemTick()); }

/* Horizon's hardware RTC (whole seconds) once, then the monotonic counter:
 * offline-capable wall clock synced directly from Switch 2's Horizon clock
 * services (UserSystemClock -> NetworkSystemClock -> LocalSystemClock),
 * later refined by SNTP once WLAN is online (kernel/net/net.c). */
static int time_svc_inited;

static void ensure_time_init(void)
{
	if (!time_svc_inited) {
		if (R_SUCCEEDED(timeInitialize()))
			time_svc_inited = 1;
	}
}

#define CLOCK_STATE "sdmc:/switch/NX2PC/clock-state.txt"
static const char *clock_src = "unknown";
static uint64_t raw_base, raw_start_ns;
static Mutex clock_lock;

const char *nx2h_clock_source(void)
{
	return clock_src;
}

static void save_anchor(uint64_t raw, uint64_t utc, int measured)
{
	if (!nx2_valid_epoch(raw) || !nx2_valid_epoch(utc))
		return;
	FILE *f = fopen(CLOCK_STATE, "w");
	if (!f) {
		NX2_LOGW(TIME, 15013, "clock save failed errno=%d", errno);
		return;
	}
	int rc = fprintf(f, "%llu %llu %d\n", (unsigned long long)raw, (unsigned long long)utc, measured);
	if (fclose(f) || rc < 0)
		NX2_LOGW(TIME, 15013, "clock save incomplete");
}

void nx2h_clock_save(uint64_t utc)
{
	save_anchor(raw_base + (nx2h_monotonic_ns() - raw_start_ns) / 1000000000ULL, utc, 1);
}

int64_t nx2h_wall_ns(void)
{
	static int64_t base;
	static uint64_t mono0;
	static int have;
	if (!__atomic_load_n(&have, __ATOMIC_ACQUIRE)) {
		mutexLock(&clock_lock);
		if (__atomic_load_n(&have, __ATOMIC_RELAXED)) {
			mutexUnlock(&clock_lock);
			return base + (int64_t)(nx2h_monotonic_ns() - mono0);
		}
		ensure_time_init();
		u64 t_user = 0, t_net = 0, t_local = 0, chosen = 0;
		const char *src = "fallback";
		uint64_t m = nx2h_monotonic_ns();
		int ok_user = R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &t_user));
		int ok_net = R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &t_net));
		int ok_local = R_SUCCEEDED(timeGetCurrentTime(TimeType_LocalSystemClock, &t_local));
		/* Prefer NetworkSystemClock if valid & newer (e.g. synced by Horizon),
		 * otherwise UserSystemClock (what the Switch 2 UI shows), else LocalSystemClock. */
		if (ok_user && nx2_valid_epoch(t_user)) {
			chosen = t_user;
			src = "UserSystemClock";
		}
		if (ok_net && nx2_valid_epoch(t_net) && (!chosen || t_net > chosen + 86400ULL)) {
			chosen = t_net;
			src = "NetworkSystemClock";
		}
		if (!chosen && ok_local && nx2_valid_epoch(t_local)) {
			chosen = t_local;
			src = "LocalSystemClock";
		}
		if (!chosen) {
			chosen = ok_user ? t_user : (ok_local ? t_local : (u64)time(NULL));
			src = ok_user ? "UserSystemClock(raw)" : "time()";
		}
		raw_base = chosen;
		raw_start_ns = m;
		unsigned long long floor = 0, prev = 0, utc = 0;
		int measured = 0;
		FILE *f = fopen("sdmc:/switch/NX2PC/installed-utc.txt", "r");
		if (f) {
			if (fscanf(f, "%llu", &floor) != 1)
				floor = 0;
			fclose(f);
		}
		f = fopen(CLOCK_STATE, "r");
		if (f) {
			if (fscanf(f, "%llu %llu %d", &prev, &utc, &measured) != 3)
				utc = 0;
			fclose(f);
		}
		struct clock_anchor anchor = { prev, utc, measured == 1 };
		chosen = nx2_clock_choose(chosen, floor, anchor, &src);
		clock_src = src;
		if (!strcmp(src, "install-estimate"))
			save_anchor(raw_base, chosen, 0);
		TimeCalendarTime cal = { 0 };
		TimeCalendarAdditionalInfo info = { 0 };
		if (R_SUCCEEDED(timeToCalendarTimeWithMyRule(chosen, &cal, &info))) {
			NX2_LOGI(TIME, 15010,
				 "guest clock (%s): %04u-%02u-%02u %02u:%02u:%02u %s (utc_off=%+ds) [user=%llu net=%llu local=%llu]",
				 src, cal.year, cal.month, cal.day, cal.hour, cal.minute, cal.second,
				 info.timezoneName, (int)info.offset,
				 (unsigned long long)t_user, (unsigned long long)t_net, (unsigned long long)t_local);
		} else {
			NX2_LOGI(TIME, 15010, "guest clock (%s): epoch=%llu [user=%llu net=%llu local=%llu]",
				 src, (unsigned long long)chosen,
				 (unsigned long long)t_user, (unsigned long long)t_net, (unsigned long long)t_local);
		}
		base = (int64_t)chosen * 1000000000LL;
		mono0 = m;
		__atomic_store_n(&have, 1, __ATOMIC_RELEASE);
		mutexUnlock(&clock_lock);
	}
	return base + (int64_t)(nx2h_monotonic_ns() - mono0);
}

int nx2h_timezone_name(char *buf, size_t size)
{
	if (!buf || size < 4)
		return -1;
	ensure_time_init();
	TimeLocationName loc;
	memset(&loc, 0, sizeof(loc));
	if (R_SUCCEEDED(timeGetDeviceLocationName(&loc)) && loc.name[0]) {
		snprintf(buf, size, "%.35s", loc.name);
		return 0;
	}
	snprintf(buf, size, "UTC");
	return -1;
}

void nx2h_random(void *buf, size_t len) { randomGet(buf, len); }

/* ---- network ---- */
static int net_ready;

int nx2h_net_ready(void) { return net_ready; }

int nx2h_net_init(uint32_t *dns, uint32_t *dns2)
{
	if (net_ready)
		goto resolvers;
	/* Firefox Ounce's settings (gx/host_nx.c), working on the console under
	 * Civ VII and MKW: room for a browser's connections; else the default */
	SocketInitConfig config = *socketGetDefaultInitConfig();
	config.tcp_tx_buf_size = 0x4000;
	config.tcp_rx_buf_size = 0x8000;
	config.tcp_tx_buf_max_size = 0x100000;
	config.tcp_rx_buf_max_size = 0x100000;
	config.sb_efficiency = 8;
	/* A call to the console's network keeps a session until it returns. The
	 * NAT's poll() has one nearly all the time, the bridge's listener
	 * another, and each bridge connection one more while it waits for a
	 * command (up to 30 s). Of the library's three none was left then for
	 * what the guest sends, and that waits with the guest kernel's only CPU
	 * held: with a computer connected, the whole system stood still for
	 * seconds as soon as a program used the network. Nintendo's own library
	 * allows 14. */
	config.num_bsd_sessions = 8;
	NX2_OP(NET, 14010, "socketInitialize (large buffers, %u sessions)", config.num_bsd_sessions);
	Result rc = socketInitialize(&config);
	NX2_OP(NET, 14011, "socketInitialize = %#x", rc);
	if (R_FAILED(rc)) {
		config.num_bsd_sessions = 3;
		rc = socketInitialize(&config);
		NX2_LOGW(NET, 14016, "8 sessions refused, 3 instead: %#x", rc);
	}
	if (R_FAILED(rc)) {
		NX2_OP(NET, 14012, "socketInitializeDefault");
		rc = socketInitializeDefault();
		NX2_OP(NET, 14013, "socketInitializeDefault = %#x", rc);
	}
	if (R_FAILED(rc)) {
		NX2_LOGW(NET, 14014, "no sockets: %#x", rc);
		return NX2H_EINVAL;
	}
	net_ready = 1;
resolvers:
	*dns = *dns2 = 0;
	NX2_OP(NET, 14015, "nifm: resolvers");
	if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
		u32 addr = 0, mask = 0, gw = 0, d1 = 0, d2 = 0;
		if (R_SUCCEEDED(nifmGetCurrentIpConfigInfo(&addr, &mask, &gw, &d1, &d2))) {
			*dns = d1;
			*dns2 = d2;
		}
		nifmExit();
	}
	return 0;
}

const char *nx2h_app_dir(void) { return "sdmc:/switch/NX2PC"; }

int nx2h_card_space(uint64_t *total, uint64_t *avail)
{
	FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
	s64 all = 0, left = 0;
	if (!fs || R_FAILED(fsFsGetTotalSpace(fs, "/", &all)) || R_FAILED(fsFsGetFreeSpace(fs, "/", &left)) ||
	    all <= 0 || left < 0)
		return NX2H_EINVAL;
	*total = (uint64_t)all;
	*avail = (uint64_t)left;
	return 0;
}
const char *nx2h_diag_dir(void) { return "sdmc:/NX2Diagnostics/NX2PC"; }
const char *nx2h_exchange_dir(void) { return "sdmc:/NX2PC"; }

enum { HEAP_BASELINE_MAX = 16 };
static struct {
	u64 addr, size;
	u32 type, attr, perm;
} heap_baseline[HEAP_BASELINE_MAX];
static int heap_baseline_n;
static int heap_baseline_done;
static int fini_kept_err;

static int is_heap_baseline(const MemoryInfo *mi)
{
	for (int i = 0; i < heap_baseline_n; i++) {
		if (heap_baseline[i].addr == mi->addr && heap_baseline[i].size == mi->size &&
		    heap_baseline[i].type == mi->type && heap_baseline[i].attr == mi->attr &&
		    heap_baseline[i].perm == mi->perm)
			return 1;
	}
	return 0;
}

void nx2h_heap_baseline(void)
{
	if (heap_baseline_done)
		return;
	heap_baseline_done = 1;
	u64 end = heap_end(), start = heap_start();
	if (!start || end <= start)
		return;
	for (u64 a = start; a < end;) {
		MemoryInfo mi = { 0 };
		u32 pi;
		if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || mi.addr > a || mi.addr + mi.size <= a)
			break;
		if ((mi.type & MemState_Type) == MemType_Heap &&
		    (mi.perm != Perm_Rw || (mi.attr & ~MemAttr_IsDeviceMapped))) {
			if (heap_baseline_n < HEAP_BASELINE_MAX) {
				heap_baseline[heap_baseline_n].addr = mi.addr;
				heap_baseline[heap_baseline_n].size = mi.size;
				heap_baseline[heap_baseline_n].type = mi.type;
				heap_baseline[heap_baseline_n].attr = mi.attr;
				heap_baseline[heap_baseline_n].perm = mi.perm;
				heap_baseline_n++;
			}
			NX2_LOGI(MEM, 3053, "heap baseline at %#llx size %#llx type %#x attr %#x perm %#x",
				 (unsigned long long)mi.addr, (unsigned long long)mi.size, mi.type, mi.attr, mi.perm);
		}
		a = mi.addr + mi.size;
	}
}

int nx2h_audit_heap(const char *phase, int log_details)
{
	int odd = fini_kept_err, total_odd = fini_kept_err;
	u64 end = heap_end(), start = heap_start();
	if (!start || end <= start) {
		if (log_details)
			NX2_LOGW(MEM, 3051, "heap[%s] bounds unavailable", phase ? phase : "?");
		return odd + 1;
	}
	for (u64 a = start; a < end;) {
		MemoryInfo mi = { 0 };
		u32 pi;
		if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || mi.addr > a || mi.addr + mi.size <= a) {
			odd++;
			total_odd++;
			break;
		}
		if ((mi.type & MemState_Type) == MemType_Heap &&
		    (mi.perm != Perm_Rw || (mi.attr & ~MemAttr_IsDeviceMapped))) {
			int base = is_heap_baseline(&mi);
			if (log_details && total_odd < 32)
				NX2_LOGW(MEM, 3051, "heap[%s] at %#llx size %#llx type %#x attr %#x perm %#x%s",
					 phase ? phase : "?", (unsigned long long)mi.addr,
					 (unsigned long long)mi.size, mi.type, mi.attr, mi.perm,
					 base ? " (baseline)" : "");
			total_odd++;
			if (!base)
				odd++;
		}
		a = mi.addr + mi.size;
	}
	return odd;
}

/* Hands back what is left (guest data in the heap may still carry changed
 * rights) and checks that every block of the heap is plain RW heap memory
 * again, as the loader and the next program expect. Returns the number of
 * heap blocks that are not. */
int nx2h_fini(void)
{
	int fatal = __atomic_load_n(&fatal_shutdown_flag, __ATOMIC_ACQUIRE);
	mutexLock(&lock);
	int left = heap_data_n, kept = 0;
	if (!fatal && !emergency.used) {
		free(emergency.base);
		emergency.base = NULL;
	}
	while (heap_data_n) {
		heap_data_n--;
		u64 a = heap_data[heap_data_n].addr, l = heap_data[heap_data_n].len;
		Result pr = set_perm_range(a, l, Perm_Rw);
		if (R_SUCCEEDED(pr)) {
			/* On fatal exit with stray worker threads, restore Perm_Rw
			 * without mutating malloc free-list headers under them. */
			if (!fatal)
				guest_give_locked((void *)a, l);
		} else {
			kept++;
		}
		st.data_maps--;
		st.data_bytes -= l;
		charge(-(int64_t)l);
	}
	if (!fatal && guest_block && guest.free == guest.len) {
		guest.len = 0;
		free(guest_block);
		guest_block = NULL;
	}
	if (st.threads > 0) {
		int logged = 0;
		for (int i = 0; i < ALL_THREADS && logged < 8; i++) {
			struct tstart *s = all_threads[i];
			if (!s)
				continue;
			NX2_LOGW(THREAD, 5015, "thread still open at fini: slot=%d ptr=%p fn=%p prio=%d",
				 i, (void *)s, (void *)s->fn, s->prio);
			logged++;
		}
	}
	mutexUnlock(&lock);
	if (left)
		NX2_LOGW(MEM, 3050, "%d guest data blocks still held at exit, released (%d could not be made RW)", left,
			 kept);
	fini_kept_err = kept;
	if (ro_ok) {
		serviceClose(&ro);
		ro_ok = 0;
	}
	if (time_svc_inited) {
		timeExit();
		time_svc_inited = 0;
	}
	/* Verify only. Only tracked guest pages may have their permissions
	 * restored. Never modify a whole MemoryInfo range spanning the loader. */
	return nx2h_audit_heap("fini", 1);
}

/* ---- fault isolation & controlled fatal shutdown ---- */
void nx2h_set_guest_fault_handler(nx2h_guest_fault_fn fn)
{
	__atomic_store_n(&guest_fault_hook, fn, __ATOMIC_RELEASE);
}

void nx2h_request_fatal_shutdown(const char *reason)
{
	if (!__atomic_exchange_n(&fatal_shutdown_flag, 1, __ATOMIC_ACQ_REL)) {
		if (reason && *reason)
			snprintf(fatal_reason_buf, sizeof(fatal_reason_buf), "%s", reason);
		else
			snprintf(fatal_reason_buf, sizeof(fatal_reason_buf), "fatal error");
	}
}

int nx2h_fatal_requested(void)
{
	return __atomic_load_n(&fatal_shutdown_flag, __ATOMIC_ACQUIRE);
}

const char *nx2h_fatal_reason(void)
{
	return fatal_reason_buf[0] ? fatal_reason_buf : "fatal error";
}

void nx2h_arm_main_recovery(void *jmpbuf_ptr)
{
	main_recovery_jb = (jmp_buf *)jmpbuf_ptr;
	__atomic_store_n(&main_recovery_armed, 1, __ATOMIC_RELEASE);
}

void nx2h_disarm_main_recovery(void)
{
	__atomic_store_n(&main_recovery_armed, 0, __ATOMIC_RELEASE);
	main_recovery_jb = NULL;
}

/* Override libounce's weak exception-stack symbols (default stack is only 1 KiB,
 * far too small for diagnostics) and handle exceptions even when debug flags are
 * set. __libnx_exception_entry uses svcReturnFromException (SVC 0x28, allowed by
 * ldr:ro) and jumps to __libnx_exception_handler; returning would call svcBreak
 * and crash the host game, so this handler NEVER returns. */
alignas(16) u8 __nx_exception_stack[0x10000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
u32 __nx_exception_ignoredebug = 1;

static int map_exception_sig(const ThreadExceptionDump *ctx)
{
	u32 ec = (ctx->esr >> 26) & 0x3fu;
	switch (ctx->error_desc) {
	case ThreadExceptionDesc_InstructionAbort:
		return 11; /* SIGSEGV */
	case ThreadExceptionDesc_MisalignedPC:
	case ThreadExceptionDesc_MisalignedSP:
	case ThreadExceptionDesc_SError:
		return 7;  /* SIGBUS */
	case ThreadExceptionDesc_BadSVC:
		return 31; /* SIGSYS */
	case ThreadExceptionDesc_Trap:
		return ec == 0x3cu ? 5 /* SIGTRAP */ : 4 /* SIGILL */;
	default:
		if (ec == 0x24u || ec == 0x25u)
			return (ctx->esr & 0x3fu) == 0x21u ? 7 : 11;
		if (ec == 0x20u || ec == 0x21u)
			return 11;
		if (ec == 0x00u || ec == 0x0eu || ec == 0x18u)
			return 4;
		if (ec == 0x3cu)
			return 5;
		return 11;
	}
}

/* The main thread's way back (main_recovery_jb) is used up or was never
 * there. While Linux runs, returning to the loader would unload this program
 * under our other threads: the loader then terminates the host game ("the
 * program left threads running that it could not park"). */
static void leave_main(int code) __attribute__((noreturn));
static void leave_main(int code)
{
	if (__atomic_load_n(&runtime_on, __ATOMIC_ACQUIRE))
		nx2h_exit_force("second failure of the main thread");
	exit(code);
}

void __libnx_exception_handler(ThreadExceptionDump *ctx)
{
	uint64_t tls_key = (uint64_t)(uintptr_t)armGetTls();
	struct nx2h_fault_ctx fc = {0};
	fc.sig = map_exception_sig(ctx);
	fc.error_desc = ctx->error_desc;
	fc.esr = ctx->esr;
	fc.pc = ctx->pc.x;
	fc.far = ctx->far.x;
	fc.sp = ctx->sp.x;
	fc.lr = ctx->lr.x;
	fc.x0 = ctx->cpu_gprs[0].x;
	fc.x16 = ctx->cpu_gprs[16].x;
	fc.host_key = tls_key;

	/* Fast, lock-free, TLS-free check: did a guest thread fault in guest code?
	 * If so, immediately leave the shared exception stack and kill ONLY that
	 * guest process; KDE Plasma, LKL and the Switch 2 host game keep running. */
	uint64_t host_sp = 0, host_tp = 0;
	void (*recover_fn)(void *) = NULL;
	void *recover_arg = NULL;
	nx2h_fault_tramp_fn tramp = NULL;
	nx2h_guest_fault_fn hook = __atomic_load_n(&guest_fault_hook, __ATOMIC_ACQUIRE);
	if (hook && hook(&fc, &host_sp, &host_tp, &recover_fn, &recover_arg, &tramp)) {
		tramp(host_sp, host_tp, recover_fn, recover_arg);
		/* unreachable */
	}

	/* Non-guest fault (or guest fault while inside host/runtime/LKL code):
	 * restore host tpidr_el0 if this was a guest thread, log crash, request
	 * controlled shutdown back to Homebrew Menu without crashing the host game. */
	if (host_tp)
		__asm__ volatile("msr tpidr_el0, %0" :: "r"(host_tp));

	static volatile int fatal_logged;
	if (!__atomic_exchange_n(&fatal_logged, 1, __ATOMIC_ACQ_REL)) {
		char detail[640], trace[384];
		nx2h_trace_format(trace, sizeof(trace), &fc.trace);
		snprintf(detail, sizeof(detail),
			 "host/kernel exception desc=%#x esr=%#x sig=%d pc=%#llx far=%#llx lr=%#llx sp=%#llx tls=%#llx %s",
			 fc.error_desc, fc.esr, fc.sig, (unsigned long long)fc.pc, (unsigned long long)fc.far,
			 (unsigned long long)fc.lr, (unsigned long long)fc.sp, (unsigned long long)tls_key, trace);
		nx2diag_crash("horizon_exception", detail);
		nx2h_request_fatal_shutdown(detail);
	} else {
		nx2h_request_fatal_shutdown("secondary horizon exception");
	}

	if (tls_key == main_tls_key && __atomic_load_n(&main_recovery_armed, __ATOMIC_ACQUIRE) && main_recovery_jb) {
		__atomic_store_n(&main_recovery_armed, 0, __ATOMIC_RELEASE);
		longjmp(*main_recovery_jb, 1);
	}
	if (tls_key != main_tls_key) {
		nx2h_thread_exit();
	}
	leave_main(128 + (fc.sig & 0x7f));
}

/* Let the main thread decide whether the loader can safely take over. */
void nx2h_exit(int code)
{
	uint64_t tls_key = (uint64_t)(uintptr_t)armGetTls();
	char reason[128];
	snprintf(reason, sizeof(reason), "fatal kernel/host exit (code %d)", code);
	NX2_LOGF(BOOT, 2390, "%s: emergency shutdown requested", reason);
	nx2diag_flush(1);
	nx2h_request_fatal_shutdown(reason);
	if (tls_key == main_tls_key && __atomic_load_n(&main_recovery_armed, __ATOMIC_ACQUIRE) && main_recovery_jb) {
		__atomic_store_n(&main_recovery_armed, 0, __ATOMIC_RELEASE);
		longjmp(*main_recovery_jb, 1);
	}
	if (tls_key != main_tls_key) {
		nx2h_thread_exit();
	}
	leave_main(code);
}

/* Contract check on the console: the id create hands out is the id the
 * thread sees as its own (LKL relies on it). 1: holds, 0: broken. */
static volatile uint64_t probe_seen;
static void probe_entry(void *arg) { (void)arg; probe_seen = nx2h_thread_self(); }
int nx2h_thread_selftest(void)
{
	nx2h_thread_t t = 0;
	probe_seen = 0;
	if (nx2h_thread_create(&t, probe_entry, NULL, NULL, 16 * 1024, -1))
		return -1;
	uint64_t id = t;
	nx2h_thread_join(t);
	return probe_seen == id && id != nx2h_thread_self();
}

/* ---- closed from the HOME menu ----
 * The guests get 10 s of the system's 15 s. Giving the code images back
 * before the end is a courtesy, not a condition: the ldr:ro session
 * (20261208.1, read from their binaries) both close their copy of the
 * process handle when the process' session ends, however it ended. */
#define EXIT_GUESTS_MS 10000
#define EXIT_FORCE_MS 12000
static volatile u64 exit_asked;
static volatile int exit_over;
static Thread exit_guard;
static int exit_guard_on;

/* CPU affinity and priority cannot certify that a thread has stopped.
 * In particular, do not start an unjoinable spinner on a core and then
 * unmap executable code out from under a worker. */
void nx2h_exit_force(const char *why)
{
	static volatile int once;
	while (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL))
		svcSleepThread(1000000000LL);   /* the other caller ends the process */
	nx2h_request_fatal_shutdown(why);
	int workers = nx2h_quiesce_threads(1200);   /* a blocked one needs up to a second */
	int main = (uint64_t)(uintptr_t)armGetTls() == main_tls_key;
	int release = nx2_forced_release(main, workers) && ro_ok;
	nx2diag_emergency("HOME forced exit: %s workers=%d main=%d release_ro=%d", why, workers, main, release);
	if (release) {
		const struct { u64 pid; } in = { 0 };
		Result rc = serviceDispatchIn(&ro, RO_RELEASE_JIT_CODE, in, .in_send_pid = true);
		nx2diag_emergency("RO ReleaseJitCode rc=%#x", rc);
		serviceClose(&ro);
		ro_ok = 0;
	}
	appletUnlockExit();
	svcExitProcess();
	for (;;)
		svcSleepThread(1000000000LL);
}

static void exit_guard_loop(void *arg)
{
	(void)arg;
	while (nx2h_monotonic_ns() - exit_asked < EXIT_FORCE_MS * 1000000ULL) {
		if (__atomic_load_n(&exit_over, __ATOMIC_ACQUIRE))
			return;
		svcSleepThread(20000000LL);
	}
	nx2h_exit_force("the orderly shutdown takes too long");
}

void nx2h_exit_asked(void)
{
	if (exit_asked)
		return;
	exit_asked = nx2h_monotonic_ns();
	if (R_SUCCEEDED(threadCreate(&exit_guard, exit_guard_loop, NULL, NULL, 0x8000, 0x2B, -2))) {
		if (R_SUCCEEDED(threadStart(&exit_guard)))
			exit_guard_on = 1;
		else
			threadClose(&exit_guard);
	}
	NX2_OP(SHUTDOWN, 30031, "closed from the HOME menu: orderly shutdown, forced after %d s (guard %s)",
	       EXIT_FORCE_MS / 1000, exit_guard_on ? "on" : "off");
}

int nx2h_exit_left(int ms)
{
	if (!exit_asked)
		return ms;
	int64_t left = EXIT_GUESTS_MS - (int64_t)((nx2h_monotonic_ns() - exit_asked) / 1000000ULL);
	return left <= 0 ? 0 : left < ms ? (int)left : ms;
}

void nx2h_exit_done(void)
{
	__atomic_store_n(&exit_over, 1, __ATOMIC_RELEASE);
	if (exit_guard_on) {
		threadWaitForExit(&exit_guard);
		threadClose(&exit_guard);
		exit_guard_on = 0;
	}
}


/* the trampoline's thread lookup key on Horizon: the thread's TLS region */
uint64_t nx2_host_key(void) { return (uint64_t)(uintptr_t)armGetTls(); }

/* ---- libnx/libounce aborts (0.6.5) ----
 * libnx ends the process with svcBreak on internal errors: diagAbortWithResult
 * (threads, virtual memory, heap, applet, hid, framebuffer ...), mutex/event
 * inconsistencies, fatalThrow. None of these goes through the exception
 * handler, so on the console the host game closed without any report
 * (hardware sessions 25-33: not one horizon_exception line). Linked with
 * --wrap (host/CMakeLists.txt): the reason, the Result and the caller are
 * written to the card first, then NX2PC takes its controlled way back to
 * the menu instead of killing the game. Notification-only breaks (loader
 * DLL notices) pass through unchanged. */
extern char __start__[];
Result __real_svcBreak(u32 reason, uintptr_t address, uintptr_t size);
static void abort_guarded(const char *what, u32 reason, u32 result, uintptr_t caller)
{
	static volatile int once;
	char detail[256];
	snprintf(detail, sizeof(detail),
		 "%s reason=%#x result=%#x (module %u, description %u) caller=%#lx (image offset %#lx) thread=%s",
		 what, reason, result, result & 0x1ff, (result >> 9) & 0x1fff, (unsigned long)caller,
		 (unsigned long)(caller - (uintptr_t)__start__),
		 (uint64_t)(uintptr_t)armGetTls() == main_tls_key ? "main" : "other");
	if (!__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL))
		nx2diag_crash("libnx_abort", detail);
	nx2h_request_fatal_shutdown(detail);
	if ((uint64_t)(uintptr_t)armGetTls() == main_tls_key && __atomic_load_n(&main_recovery_armed, __ATOMIC_ACQUIRE) &&
	    main_recovery_jb) {
		__atomic_store_n(&main_recovery_armed, 0, __ATOMIC_RELEASE);
		longjmp(*main_recovery_jb, 1);
	}
	if ((uint64_t)(uintptr_t)armGetTls() != main_tls_key) {
		nx2h_thread_exit();
	}
	leave_main(134);
}

Result __wrap_svcBreak(u32 reason, uintptr_t address, uintptr_t size)
{
	if (reason & BreakReason_NotificationOnlyFlag)
		return __real_svcBreak(reason, address, size);
	u32 result = 0;
	if (address && size == sizeof(u32))
		result = *(const volatile u32 *)address;   /* diagAbortWithResult: &res, 4 */
	abort_guarded("svcBreak", reason, result, (uintptr_t)__builtin_return_address(0));
	return 0;
}

void __wrap_fatalThrow(Result err)
{
	abort_guarded("fatalThrow", 0, err, (uintptr_t)__builtin_return_address(0));
	for (;;)
		svcSleepThread(1000000000LL);
}

void __wrap_fatalThrowWithPolicy(Result err, FatalPolicy type)
{
	(void)type;
	abort_guarded("fatalThrowWithPolicy", 0, err, (uintptr_t)__builtin_return_address(0));
	for (;;)
		svcSleepThread(1000000000LL);
}

void __wrap_fatalThrowWithContext(Result err, FatalPolicy type, FatalCpuContext *ctx)
{
	(void)type;
	(void)ctx;
	abort_guarded("fatalThrowWithContext", 0, err, (uintptr_t)__builtin_return_address(0));
	for (;;)
		svcSleepThread(1000000000LL);
}
