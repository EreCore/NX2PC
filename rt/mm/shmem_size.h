/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>

/* All sizes are page multiples. Anonymous objects never grow by inode.
 * Leave some headroom for resizing file-backed pools, but do not double a
 * large allocation (e.g. a 32 MiB audio ring) on a fragmented host heap. */
static inline uint64_t nx2_sh_capacity(uint64_t bytes, int anonymous)
{
	if (anonymous || bytes >= (16ULL << 20))
		return bytes;
	uint64_t align = bytes < (1ULL << 20) ? 65536 : (2ULL << 20);
	return (2 * bytes + align - 1) & ~(align - 1);
}
