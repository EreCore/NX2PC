/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../../gfx/guest/nx2_vk_policy.h"

int main(void)
{
	uint32_t flags = NX2_GPU_FLAG_VULKAN | NX2_GPU_FLAG_OUNCEVK;
	return !nx2_vk_devices_allowed(NX2_GPU_FLAG_VULKAN) ||
	       nx2_vk_devices_allowed(flags) || nx2_vk_devices_allowed(0) ||
	       nx2_vk_devices_allowed(flags | NX2_GPU_FLAG_EGL_GLES | NX2_GPU_FLAG_HW_ACCEL);
}
