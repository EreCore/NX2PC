/* SPDX-License-Identifier: GPL-2.0-or-later
 * How far the Linux disk may grow. Arithmetic only (grow.c, test_grow.c);
 * every size in bytes. */
#ifndef NX2_GROW_POLICY_H
#define NX2_GROW_POLICY_H
#include <stdint.h>

#define NX2_GIB (1ULL << 30)

/* What always stays free on the card: games, their updates and screenshots
 * live there too. A twentieth of the card, but 2 GiB at least and 8 at most. */
static inline uint64_t nx2_card_reserve(uint64_t card)
{
	uint64_t r = card / 20;
	return r < 2 * NX2_GIB ? 2 * NX2_GIB : r > 8 * NX2_GIB ? 8 * NX2_GIB : r;
}

struct nx2_grow_in {
	uint64_t segment, capacity, most;   /* as in struct nx2_blk_shape */
	uint64_t fs;                        /* the file system now */
	uint64_t card, card_free;           /* 0: not measured */
	int limit_gb;                       /* the user's: 0 automatic, -1 does not grow */
};

/* How much larger the file system can become, up to a whole segment.
 * Segments that are there already need nothing from the card. */
static inline uint64_t nx2_disk_growth(const struct nx2_grow_in *g)
{
	if (!g->segment || !g->fs || g->limit_gb < 0)
		return 0;
	uint64_t top = g->capacity / g->segment, keep = nx2_card_reserve(g->card);
	if (g->card && g->card_free > keep)
		top += (g->card_free - keep) / g->segment;
	top *= g->segment;
	if (top > g->most)
		top = g->most;
	if (g->limit_gb && top > (uint64_t)g->limit_gb * NX2_GIB)
		top = (uint64_t)g->limit_gb * NX2_GIB;
	return top > g->fs ? top - g->fs : 0;
}

/* What programs get of so many new bytes: a 64th becomes tables of files,
 * and of the rest a 20th stays reserved for root, as on the rest. */
static inline uint64_t nx2_disk_usable(uint64_t bytes)
{
	bytes -= bytes / 64;
	return bytes - bytes / 20;
}
#endif
