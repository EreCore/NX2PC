/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_FIREFOX_H
#define NX2_FIREFOX_H
#include <stdint.h>

#define NX2_SYS_NURSERY_RESERVE 0x4e5830u
#define NX2_SYS_GC_COMMIT       0x4e5831u
#define NX2_SYS_MOZ_ABORT       0x4e5832u
#define NX2_NURSERY_BYTES (128ULL << 20)

/* Only the staged copy of the exact Arch aarch64 Firefox build. */
int nx2_nursery_rewrite(uint8_t *image, uint64_t span, uint64_t fingerprint);
int nx2_firefox_abort_rewrite(uint8_t *image, uint64_t span, uint64_t fingerprint);
/* Exact LibreWolf 162.0.1-1 linux-arm64 build (word-checked). */
int nx2_librewolf_nursery_rewrite(uint8_t *image, uint64_t span);
int nx2_librewolf_abort_rewrite(uint8_t *image, uint64_t span);
#endif
