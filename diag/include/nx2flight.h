/* SPDX-License-Identifier: GPL-2.0-or-later
 * Flight recorder (development builds): what every thread did last.
 *
 * When a fault isn't delivered, the log may lack its last seconds.
 * When dev flight tracing is enabled, events of 16 bytes
 * go into a ring buffer.
 * Off, an event costs one load. */
#ifndef NX2_FLIGHT_H
#define NX2_FLIGHT_H
#include <stdint.h>

enum {
	NX2F_SYS = 1,      /* tid, system call: enters */
	NX2F_RET,          /* tid, result */
	NX2F_RUN,          /* tid, pid: a host thread goes on with it */
	NX2F_PARK,         /* tid */
	NX2F_MAP,          /* code image: pages << 40 | address >> 12 */
	NX2F_MAPPED,       /* result */
	NX2F_UNMAP,
	NX2F_UNMAPPED,
	NX2F_PROT,         /* rights of data: pages << 40 | address >> 12 */
	NX2F_PROTECTED,
	NX2F_OP,           /* event number of a critical operation (NX2_OP) */
	NX2F_DISK,         /* bytes << 1 | write */
	NX2F_DISKED,
	NX2F_THREAD,       /* a host thread starts or ends */
	NX2F_FRAME,        /* the host presents a picture: 1 begins, 0 done */
	NX2F_DATA,         /* guest memory: pages << 40 | address >> 12 */
	NX2F_DATAFREE,
	NX2F_NOTE,         /* one packet of 8-byte chunks, tid = total byte count */
	NX2F_VM_PC,        /* guest tid, syscall instruction */
	NX2F_VM_ADDR,      /* guest tid, exact address */
	NX2F_VM_LEN,       /* guest tid, length */
	NX2F_VM_ARG,       /* guest tid, protection or advice */
};

struct nx2flight_event { uint32_t us; uint8_t type, core; uint16_t tid; uint64_t arg; };
#define NX2F_NOTE_BYTES 640

#ifdef NX2_DEV_BUILD
extern volatile int nx2flight_on;
void nx2flight_add(int type, int tid, uint64_t arg);
static inline void nx2flight(int type, int tid, uint64_t arg)
{
	if (__builtin_expect(__atomic_load_n(&nx2flight_on, __ATOMIC_RELAXED), 0))
		nx2flight_add(type, tid, arg);
}
/* Already sanitized, never file contents, arguments or environment. */
void nx2flight_note(const char *text);
/* The sender: up to max events not yet taken, oldest first; *lost counts
 * what the ring has overwritten. */
int nx2flight_take(struct nx2flight_event *out, int max, uint64_t *lost);
#else
static inline void nx2flight(int type, int tid, uint64_t arg) { (void)type; (void)tid; (void)arg; }
static inline void nx2flight_note(const char *text) { (void)text; }
#endif
static inline uint64_t nx2flight_range(uint64_t addr, uint64_t len) { return (len >> 12) << 40 | (addr >> 12 & 0xffffffffffULL); }
#endif
