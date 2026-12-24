/* SPDX-License-Identifier: GPL-2.0-or-later
 * host/extents.h against a shadow map, page by page, and the case it was
 * written for: small pieces that stay must not break up the large ones. */
#include <stdio.h>
#include <stdlib.h>
#include "../extents.h"

#define PAGE 4096ULL
#define MIB (1ULL << 20)
#define PAGES (256 * 256)   /* 256 MiB */
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static struct nx2_extents x;
static unsigned char used[PAGES];
static struct { uint64_t a, len; } b[20000];
static const uint64_t base = 0x15c100000ULL;

static int shadow(uint64_t a, uint64_t len, int from)
{
	for (uint64_t p = (a - base) / PAGE, e = p + len / PAGE; p < e; p++) {
		if (p >= PAGES || used[p] != from)
			return -1;
		used[p] = !from;
	}
	return 0;
}

static int consistent(void)
{
	uint64_t free = 0;
	for (int i = 0; i < x.n; i++) {
		if (!x.f[i].len || (i && x.f[i - 1].a + x.f[i - 1].len >= x.f[i].a))
			return 0;
		for (uint64_t p = (x.f[i].a - base) / PAGE, e = p + x.f[i].len / PAGE; p < e; p++)
			if (used[p])
				return 0;
		free += x.f[i].len;
	}
	uint64_t n = 0;
	for (int p = 0; p < PAGES; p++)
		n += !used[p];
	return free == x.free && free == n * PAGE;
}

int main(void)
{
	struct nx2h_hold top = {base + 6 * MIB, 2 * MIB, 1, NULL};
	struct nx2h_hold bottom = {base, MIB, 2, &top};
	nx2_extents_init(&x, base, 8 * MIB);
	CHECK(nx2_extents_pick(&x, 2 * MIB, MIB, &bottom, 1) == base + 4 * MIB);
	CHECK(nx2_extents_pick(&x, 2 * MIB, MIB, &bottom, 2) == top.addr);
	CHECK(nx2_extents_pick(&x, PAGE, PAGE, &bottom, 0) == base + MIB);
	CHECK(nx2_extents_pick(&x, PAGE, PAGE, &bottom, 1) == base);
	CHECK(nx2_extents_claim(&x, base, PAGE) && nx2_extents_claim(&x, base + 3 * MIB, 2 * MIB));
	CHECK(!nx2_extents_claim(&x, base + 2 * MIB, 2 * MIB));
	CHECK(x.free == 2 * MIB - 2 * PAGE);
	srand(54);
	nx2_extents_init(&x, base, PAGES * PAGE);
	int nb = 0, refused = 0;
	for (int step = 0; step < 200000; step++) {
		if (nb && (rand() % 100 < 49 || nb == 20000)) {
			int k = rand() % nb;
			CHECK(!nx2_extents_give(&x, b[k].a, b[k].len));
			CHECK(!shadow(b[k].a, b[k].len, 1));
			b[k] = b[--nb];
		} else {
			uint64_t len = rand() % 20 ? (1 + rand() % 64) * PAGE : (1 + rand() % 12) * MIB + (rand() % 3) * PAGE;
			uint64_t align = len >= MIB ? MIB : rand() % 8 ? PAGE : 65536;
			uint64_t a = nx2_extents_take(&x, len, align);
			if (!a) {
				refused++;
				continue;
			}
			CHECK(!(a % align) && !shadow(a, len, 0));
			b[nb].a = a;
			b[nb++].len = len;
		}
		if (step % 5000 == 0)
			CHECK(consistent());
	}
	CHECK(consistent() && refused);
	/* what must be refused */
	CHECK(nx2_extents_give(&x, b[0].a, b[0].len) == 0 && nx2_extents_give(&x, b[0].a, b[0].len) == -1);
	CHECK(!shadow(b[0].a, b[0].len, 1));
	b[0] = b[--nb];
	CHECK(nx2_extents_give(&x, base - PAGE, PAGE) == -1 && nx2_extents_give(&x, base + PAGES * PAGE, PAGE) == -1);
	CHECK(nx2_extents_give(&x, base + (PAGES - 1) * PAGE, 2 * PAGE) == -1);
	CHECK(!nx2_extents_take(&x, 0, PAGE) && !nx2_extents_take(&x, (PAGES + 1) * PAGE, PAGE));
	while (nb) {
		nb--;
		CHECK(!nx2_extents_give(&x, b[nb].a, b[nb].len));
		CHECK(!shadow(b[nb].a, b[nb].len, 1));
	}
	CHECK(consistent() && x.n == 1 && x.free == PAGES * PAGE);

	/* half full, every other small piece freed again: the rest stays whole */
	int n = 0;
	while (x.free > 136 * MIB)
		CHECK((b[n].len = (1 + rand() % 32) * PAGE) && (b[n].a = nx2_extents_take(&x, b[n].len, PAGE)) && ++n);
	for (int i = 0; i < n; i += 2)
		CHECK(!nx2_extents_give(&x, b[i].a, b[i].len));
	CHECK(nx2_extents_largest(&x) >= 135 * MIB && nx2_extents_take(&x, 132 * MIB + 4 * PAGE, MIB));

	/* best-fit reuses tight holes instead of chipping larger free regions */
	nx2_extents_init(&x, base, 4 * MIB);
	uint64_t hole512 = nx2_extents_take(&x, 512 * 1024ULL, PAGE);
	uint64_t guard0 = nx2_extents_take(&x, PAGE, PAGE);
	uint64_t hole4 = nx2_extents_take(&x, PAGE, PAGE);
	uint64_t rest0 = nx2_extents_take(&x, x.free, PAGE);
	CHECK(hole512 && guard0 && hole4 && rest0);
	CHECK(!nx2_extents_give(&x, hole512, 512 * 1024ULL));
	CHECK(!nx2_extents_give(&x, hole4, PAGE));
	CHECK(nx2_extents_take(&x, PAGE, PAGE) == hole4);
	CHECK(nx2_extents_take(&x, 512 * 1024ULL, PAGE) == hole512);

	nx2_extents_init(&x, base, 32 * MIB);
	uint64_t hole16 = nx2_extents_take(&x, 16 * MIB, MIB);
	uint64_t guard1 = nx2_extents_take(&x, MIB, MIB);
	uint64_t hole2 = nx2_extents_take(&x, 2 * MIB, MIB);
	uint64_t rest1 = nx2_extents_take(&x, x.free, MIB);
	CHECK(hole16 && guard1 && hole2 && rest1);
	CHECK(!nx2_extents_give(&x, hole16, 16 * MIB));
	CHECK(!nx2_extents_give(&x, hole2, 2 * MIB));
	CHECK(nx2_extents_take(&x, 2 * MIB, MIB) == hole2);
	CHECK(nx2_extents_take(&x, 16 * MIB, MIB) == hole16);

	/* a full table refuses, and loses nothing */
	nx2_extents_init(&x, base, 1ULL << 40);
	for (int i = 0; i < NX2_EXTENTS_MAX + 10; i++)
		CHECK(nx2_extents_take(&x, PAGE, PAGE) == base + (uint64_t)i * PAGE);
	int given = 0;
	for (int i = 0; i < NX2_EXTENTS_MAX + 10; i += 2)
		given += !nx2_extents_give(&x, base + (uint64_t)i * PAGE, PAGE);
	CHECK(given == NX2_EXTENTS_MAX / 2 + 5 && x.n == given + 1);
	printf("extents ok (%d requests refused when full)\n", refused);
	return 0;
}
