/* SPDX-License-Identifier: GPL-2.0-or-later
 * A private PROT_NONE address stays reserved to its owner after its physical
 * block goes back to the allocator. Shared mappings must avoid every hold.
 * Image staging can use any block: the visible address is elsewhere.
 * All access here is under the host allocator lock. */
#ifndef NX2_HOLDS_H
#define NX2_HOLDS_H
#include "include/nx2host.h"

static inline uint64_t nx2_place(const struct nx2h_hold *holds, int pid, uint64_t lo, uint64_t hi,
				 uint64_t len, uint64_t align, int high)
{
	while (hi >= lo && hi - lo >= len) {
		uint64_t a = high ? (hi - len) & ~(align - 1) : (lo + align - 1) & ~(align - 1);
		if (a < lo || a > hi - len)
			break;
		const struct nx2h_hold *h = holds;
		for (; h; h = h->next)
			if ((!pid || pid == h->pid) && a < h->addr + h->len && h->addr < a + len)
				break;
		if (!h)
			return a;
		if (high)
			hi = h->addr;
		else
			lo = h->addr + h->len;
	}
	return 0;
}

static inline void nx2_hold_remove(struct nx2h_hold **list, struct nx2h_hold *h)
{
	while (*list && *list != h)
		list = &(*list)->next;
	if (*list)
		*list = h->next;
	h->len = 0;
	h->next = NULL;
}
#endif
