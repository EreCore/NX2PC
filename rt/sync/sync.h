/* SPDX-License-Identifier: GPL-2.0-or-later
 * Mutex, semaphore and event on top of nx2h_wait_on_address (Horizon's
 * address arbiter / a futex in the sandbox): the same code on both. */
#ifndef NX2_SYNC_H
#define NX2_SYNC_H
#include <stdint.h>

struct nx2_mutex { volatile uint32_t state; uint64_t owner; uint32_t depth; int recursive; };
struct nx2_sem { volatile uint32_t count; volatile uint32_t waiters; };

void nx2_mutex_init(struct nx2_mutex *m, int recursive);
void nx2_mutex_lock(struct nx2_mutex *m);
int nx2_mutex_trylock(struct nx2_mutex *m);
void nx2_mutex_unlock(struct nx2_mutex *m);

void nx2_sem_init(struct nx2_sem *s, uint32_t count);
void nx2_sem_up(struct nx2_sem *s);
void nx2_sem_down(struct nx2_sem *s);
/* 0 when taken, -1 on timeout (ns < 0: forever) */
int nx2_sem_down_timeout(struct nx2_sem *s, int64_t ns);
#endif
