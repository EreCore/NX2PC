/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "nx2flight.h"

#ifdef NX2_DEV_BUILD
#include <time.h>
#include <string.h>
#ifdef __SWITCH__
#include <switch.h>
#else
#include <sched.h>
#endif

#define RING 65536u   /* 1 MiB */
static struct nx2flight_event ring[RING];
static volatile uint32_t seq[RING];   /* 1 + number of the event in the slot */
static uint32_t next_in, next_out;
volatile int nx2flight_on;

static inline struct nx2flight_event event(int type, int tid, uint64_t arg)
{
#ifdef __SWITCH__
	uint32_t us = (uint32_t)(armTicksToNs(armGetSystemTick()) / 1000);
	uint8_t core = (uint8_t)svcGetCurrentProcessorNumber();
#else
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	uint32_t us = (uint32_t)((uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u);
	uint8_t core = (uint8_t)sched_getcpu();
#endif
	return (struct nx2flight_event){ us, (uint8_t)type, core, (uint16_t)tid, arg };
}

/* A syscall storm can overwrite the main ring in milliseconds. Use a
 * separate bounded queue, never waiting on a lock in a fault path. The
 * consumer sees either a complete note or none of it. One note per packet. */
#define NOTES 256
static struct note {
	struct nx2flight_event stamp;
	char text[NX2F_NOTE_BYTES];
} notes[NOTES];
static unsigned head, tail, dropped;
static unsigned char busy;

void nx2flight_note(const char *text)
{
	if (!__atomic_load_n(&nx2flight_on, __ATOMIC_RELAXED) || !*text)
		return;
	struct nx2flight_event stamp = event(NX2F_NOTE, 0, 0);
	if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) {
		__atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED);
		return;
	}
	if (head - tail == NOTES) {
		tail++;
		__atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED);
	}
	struct note *p = &notes[head++ % NOTES];
	p->stamp = stamp;
	while (p->stamp.tid < sizeof(p->text) && *text)
		p->text[p->stamp.tid++] = *text++;
	__atomic_clear(&busy, __ATOMIC_RELEASE);
}

static int take_note(struct nx2flight_event *out, int max)
{
	if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE))
		return 0;
	int n = 0;
	if (tail != head) {
		const struct note *p = &notes[tail % NOTES];
		int len = p->stamp.tid;
		if ((len + 7) / 8 <= max) {
			for (int i = 0; i < len; i += 8) {
				out[n] = p->stamp;
				memcpy(&out[n++].arg, p->text + i, len - i < 8 ? len - i : 8);
			}
			tail++;
		}
	}
	__atomic_clear(&busy, __ATOMIC_RELEASE);
	return n;
}

void nx2flight_add(int type, int tid, uint64_t arg)
{
	struct nx2flight_event e = event(type, tid, arg);
	uint32_t n = __atomic_fetch_add(&next_in, 1, __ATOMIC_RELAXED), i = n % RING;
	ring[i] = e;
	__atomic_store_n(&seq[i], n + 1, __ATOMIC_RELEASE);
}

int nx2flight_take(struct nx2flight_event *out, int max, uint64_t *lost)
{
	*lost += __atomic_exchange_n(&dropped, 0, __ATOMIC_RELAXED);
	int k = take_note(out, max);
	if (k)
		return k;
	uint32_t in = __atomic_load_n(&next_in, __ATOMIC_ACQUIRE);
	if (in - next_out > RING / 2) {   /* too late: go on near the end */
		*lost += in - next_out - RING / 4;
		next_out = in - RING / 4;
	}
	while (k < max && next_out != in) {
		uint32_t i = next_out % RING;
		if (__atomic_load_n(&seq[i], __ATOMIC_ACQUIRE) != next_out + 1)
			break;   /* still being written */
		out[k++] = ring[i];
		next_out++;
	}
	return k;
}
#endif
