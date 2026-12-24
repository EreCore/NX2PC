/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_GFX_HUD_H
#define NX2_GFX_HUD_H
#include "nx2hud.h"
#include "render.h"

struct nx2_hud_sample {
	uint64_t uptime_s, first_ms, used, available;
	int first, kms, egl, cpu, cores, per_core[8], processes, threads;
	int audio_hz, network, bridge;
};

struct nx2_hud {
	int mode, dirty, frames, intervals;
	uint64_t since, last, blit_ns, span_ns, dt[64];
	int rows, width;
	char text[9][48];
};

/* Only presentations of new content count, never HUD-only refreshes. */
void nx2_hud_frame(struct nx2_hud *h, uint64_t now, uint64_t blit_ns);
int nx2_hud_due(struct nx2_hud *h, int mode, uint64_t now);
void nx2_hud_update(struct nx2_hud *h, const struct nx2_hud_sample *s, uint64_t now);
void nx2_hud_draw(const struct nx2_hud *h, const struct nx2_canvas *c, int y);
#endif
