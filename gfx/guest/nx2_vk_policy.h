/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_VK_POLICY_H
#define NX2_VK_POLICY_H
#include "../../host/include/nx2gpu.h"

/* S73 stopped at the first device operation. No environment override
 * until the native driver's failure has been accounted for. This applies
 * only to guest entry points, never to the host's own EGL/Zink calls. */
static inline int nx2_vk_devices_allowed(uint32_t flags)
{
	return (flags & (NX2_GPU_FLAG_VULKAN | NX2_GPU_FLAG_OUNCEVK)) == NX2_GPU_FLAG_VULKAN;
}
#endif
