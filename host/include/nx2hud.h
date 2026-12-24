/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_HUD_H
#define NX2_HUD_H
#include <stdint.h>

/* Performance overlay: mode in performance-hud.txt (Plus menu, NX2 Test). */
#define NX2_SYS_HUD 0x4e5829L
enum { HUD_OFF, HUD_MINI, HUD_STANDARD, HUD_EXTENDED, HUD_MODES };
#define HUD_QUERY 0x100
int nx2_hud_mode(void);
int nx2_hud_control(uint64_t request);
/* Console: host/horizon; sandbox: host/sim/hw_sim.c (process CPU time). */
int nx2h_hud_audio(void);
int nx2h_hud_network(void);
int nx2h_hud_cpu(uint64_t now, int *per_core);

#endif
