/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2SIM_H
#define NX2SIM_H
#include <stdint.h>

/* Absent parameters leave the default unchanged. */
int nx2sim_parameter(const char *name, uint64_t max, uint64_t *value);
int nx2sim_io_error(void);
#endif
