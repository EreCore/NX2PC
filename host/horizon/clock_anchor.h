/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>

struct clock_anchor {
	uint64_t raw, utc;
	int measured;
};

static inline int nx2_valid_epoch(uint64_t t)
{
	return t >= 1704067200ULL && t < 4102444800ULL;
}

/* Return a guest-only correction. Prefer a plausible console clock. A
 * deployment timestamp supplies a lower bound, never proof of UTC sync. */
static inline uint64_t nx2_clock_choose(uint64_t raw, uint64_t floor, struct clock_anchor a, const char **src)
{
	if (!nx2_valid_epoch(floor))
		floor = 0;
	if (nx2_valid_epoch(raw) && raw >= floor && (!a.measured || raw >= a.utc))
		return raw;
	if (nx2_valid_epoch(a.raw) && nx2_valid_epoch(a.utc) && raw >= a.raw && raw < a.utc &&
	    nx2_valid_epoch(a.utc + (raw - a.raw)) && a.utc + (raw - a.raw) >= floor) {
		*src = a.measured ? "RTC+saved-SNTP" : "RTC+estimate";
		return a.utc + (raw - a.raw);
	}
	if (floor && raw < floor) {
		*src = "install-estimate";
		return floor;
	}
	if (nx2_valid_epoch(raw))
		return raw;
	*src = "invalid";
	return floor;
}
