/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>

/* libounce shares one GsvSync session between cpuwin and OunceVK. Only
 * reuse a real, successful registration for the same live generation. */
struct nx2_frame_registration {
	uint32_t handle, generation;
	uint64_t request, permitted;
};

static inline int nx2_frame_matches(const struct nx2_frame_registration *r,
				    uint32_t handle, uint32_t generation, uint64_t request)
{
	return handle && r->handle == handle && r->generation == generation && r->request == request;
}
