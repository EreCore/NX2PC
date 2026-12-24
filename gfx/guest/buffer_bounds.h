/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* Linear 32-bit scanout. Check the last addressed pixel, including a
 * possible offset, before exposing a DMA-BUF to the readback path. */
static inline int nx2_buffer_fits(uint32_t w, uint32_t h, uint32_t pitch, uint64_t off, uint64_t size)
{
	return w && h && !(off & 3) && !(pitch & 3) && (uint64_t)w * 4 <= pitch &&
	       off <= size && (uint64_t)(h - 1) * pitch + (uint64_t)w * 4 <= size - off;
}

/* Copy only visible pixels. The final row may have no trailing padding. */
static inline void nx2_copy_pixels(void *dst, uint32_t dp, const void *src, uint32_t sp,
				   uint32_t w, uint32_t h, int flip, int swap_rb, int opaque)
{
	for (uint32_t y = 0; y < h; ++y) {
		const uint8_t *s = (const uint8_t *)src + (size_t)(flip ? h - 1 - y : y) * sp;
		uint8_t *d = (uint8_t *)dst + (size_t)y * dp;
		if (!swap_rb && !opaque) {
			memcpy(d, s, (size_t)w * 4);
			continue;
		}
		uint32_t x = 0;
#if defined(__aarch64__)
		for (; x + 16 <= w; x += 16, d += 64, s += 64) {
			uint8x16x4_t p = vld4q_u8(s);
			if (swap_rb) {
				uint8x16_t r = p.val[0];
				p.val[0] = p.val[2];
				p.val[2] = r;
			}
			if (opaque)
				p.val[3] = vdupq_n_u8(255);
			vst4q_u8(d, p);
		}
#endif
		for (; x < w; x++, d += 4, s += 4) {
			d[0] = s[swap_rb ? 2 : 0];
			d[1] = s[1];
			d[2] = s[swap_rb ? 0 : 2];
			d[3] = opaque ? 255 : s[3];
		}
	}
}
