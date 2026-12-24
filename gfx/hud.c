/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "hud.h"

#define SECOND 1000000000ULL

void nx2_hud_frame(struct nx2_hud *h, uint64_t now, uint64_t blit_ns)
{
	if (!h->mode)
		return;
	if (h->last && now > h->last && h->intervals < 64) {
		uint64_t delta = now - h->last;
		h->dt[h->intervals++] = delta;
		h->span_ns += delta;
	}
	h->last = now;
	h->frames++;
	h->blit_ns += blit_ns;
}

int nx2_hud_due(struct nx2_hud *h, int mode, uint64_t now)
{
	if (mode != h->mode || (mode && now - h->since >= 2 * SECOND)) {
		*h = (struct nx2_hud){ .mode = mode, .since = now, .dirty = 1 };
		return mode != HUD_OFF;
	}
	return mode && now - h->since >= SECOND / 2;
}

static void line(struct nx2_hud *h, const char *fmt, ...)
{
	char *p = h->text[h->rows++];
	va_list args;
	va_start(args, fmt);
	vsnprintf(p, sizeof(h->text[0]), fmt, args);
	va_end(args);
	int w = (int)strlen(p) * nx2_font_12x22.w;
	if (w > h->width)
		h->width = w;
}

void nx2_hud_update(struct nx2_hud *h, const struct nx2_hud_sample *s, uint64_t now)
{
	char fps[16] = "--", avg[16] = "--", p95[16] = "--", blit[16] = "--", cpu[16] = "--";
	char up[32], first[32] = "Start ...";
	h->rows = h->width = 0;
	if (now > h->since)
		snprintf(fps, sizeof(fps), "%.1f", h->frames * 1e9 / (now - h->since));
	if (h->frames)
		snprintf(blit, sizeof(blit), "%.2f", h->blit_ns / (1e6 * h->frames));
	else
		h->last = 0;
	int n = h->intervals;
	if (n) {
		snprintf(avg, sizeof(avg), "%.1f", h->span_ns / (1e6 * n));
		if (h->mode == HUD_EXTENDED) {
			/* At most 31 intervals in a normal 500 ms window. */
			for (int i = 1; i < n; i++) {
				uint64_t v = h->dt[i];
				int j = i;
				while (j && h->dt[j - 1] > v) {
					h->dt[j] = h->dt[j - 1];
					j--;
				}
				h->dt[j] = v;
			}
			snprintf(p95, sizeof(p95), "%.1f", h->dt[(95 * n - 1) / 100] / 1e6);
		}
	}
	snprintf(up, sizeof(up), "%llu:%02u:%02u", (unsigned long long)(s->uptime_s / 3600),
		 (unsigned)(s->uptime_s / 60 % 60), (unsigned)(s->uptime_s % 60));
	if (s->first)
		snprintf(first, sizeof(first), "Start %.2f s", s->first_ms / 1000.0);
	if (h->mode == HUD_MINI) {
		line(h, "%s FPS | %s ms | %s", fps, avg, up);
	} else {
		int ext = h->mode == HUD_EXTENDED;
		if (ext)
			line(h, "%s FPS | avg %s | p95 %s ms", fps, avg, p95);
		else
			line(h, "%s FPS | %s ms", fps, avg);
		if (ext)
			line(h, "1280x720 | %s > %s", s->kms ? "KMS" : "fb0", s->egl ? "OunceVK EGL" : "Framebuffer");
		if (s->cpu >= 0)
			snprintf(cpu, sizeof(cpu), "%d%%", s->cpu);
		line(h, "CPU NX2 %s | Blit %s ms", cpu, blit);
		if (ext && s->cores > 0) {
			char cores[40] = "";
			for (int i = 0; i < s->cores && i < 8; i++) {
				size_t at = strlen(cores);
				if (s->per_core[i] >= 0)
					snprintf(cores + at, sizeof(cores) - at, " %d", s->per_core[i]);
				else
					snprintf(cores + at, sizeof(cores) - at, " --");
			}
			line(h, "Cores %%%s", cores);
		}
		if (s->used + s->available) {
			int pct = (int)(100.0 * s->used / (s->used + s->available) + 0.5);
			line(h, "RAM %llu MiB (%d%%) | %llu free", (unsigned long long)(s->used >> 20),
			     pct, (unsigned long long)(s->available >> 20));
		} else
			line(h, "RAM --");
		if (ext) {
			if (s->threads >= 0)
				line(h, "Guest %d processes | %d Threads", s->processes, s->threads);
			else
				line(h, "Guest --");
			if (s->audio_hz > 0)
				line(h, "Audio %d kHz | active", s->audio_hz / 1000);
			else
				line(h, "Audio %s", s->audio_hz == 0 ? "inactive" : "--");
			const char *net = s->network == 1 ? "Wi-Fi on" : s->network == 2 ? "LAN on" :
					  s->network == 0 ? "Network off" : "Network --";
#ifdef NX2_DEV_BUILD
			line(h, "%s | Bridge %s", net, s->bridge ? "on" : "off");
#else
			line(h, "%s", net);
#endif
			line(h, "Up %s | %s", up, first);
		}
	}
	h->dirty = 1;
	h->since = now;
	h->frames = h->intervals = 0;
	h->span_ns = h->blit_ns = 0;
}

void nx2_hud_draw(const struct nx2_hud *h, const struct nx2_canvas *c, int y)
{
	if (!h->mode || !h->rows)
		return;
	const int row = nx2_font_12x22.h;
	nx2_shade_rect(c, 8, y, h->width + 22, h->rows * row + 12, 0x091724, 198);
	nx2_fill_rect(c, 8, y, 3, h->rows * row + 12, 0x57dfc2);
	for (int i = 0; i < h->rows; i++)
		nx2_draw_text(c, &nx2_font_12x22, 20, y + 6 + i * row, h->text[i], i ? 0xf1f5fa : 0x78f5db, -1);
}
