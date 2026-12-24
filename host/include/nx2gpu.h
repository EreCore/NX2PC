/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2gpu - host-side GPU bridge interface (single address space).
 *
 * Switch 2 (host/horizon/gpu_ouncevk.c): forwards Vulkan (and optionally
 * OunceVK-GL EGL/GLES) directly to the NVIDIA T239 Ampere hardware driver
 * (libouncevk.a / libouncevk-gl.a).
 *
 * Sandbox (host/sim/gpu_sim.c): provides a conformant Vulkan 1.1 ICD backend
 * so the exact same guest Vulkan loader (libvulkan.so.1) -> libvulkan_nx2.so
 * -> nx2_hostcall pipeline and Linux Vulkan demo run end-to-end under QEMU.
 */
#ifndef NX2GPU_H
#define NX2GPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NX2_GPU_ABI_VERSION 1u

#define NX2_GPU_FLAG_HW_ACCEL (1u << 0)
#define NX2_GPU_FLAG_VULKAN   (1u << 1)
#define NX2_GPU_FLAG_EGL_GLES (1u << 2)
#define NX2_GPU_FLAG_OUNCEVK  (1u << 3)

#define NX2_SYS_GPU_INFO 0x4e5810L
#define NX2_SYS_GPU_SYM  0x4e5811L

struct nx2_gpu_info {
	uint32_t abi_version;
	uint32_t flags;
	uint32_t api_version;
	uint32_t vendor_id;
	uint32_t device_id;
	uint32_t reserved;
	char backend[32];
	char device_name[128];
	char driver_info[128];
	uint64_t hostcall_entry;
	uint64_t missing_fn;
};

int nx2h_gpu_init(void);
void nx2h_gpu_fini(void);
void nx2h_gpu_thread_fini(void);
void nx2h_gpu_info(struct nx2_gpu_info *out);
void *nx2h_gpu_symbol(const char *name);

/* The screen through OunceVK (Switch 2): an EGL window surface on the
 * default window and a GLES 3 context, on the main thread (the EGL display is
 * opened there and terminated there by nx2h_gpu_fini). Only once no
 * framebuffer is open: a process has a single GSV GPU session and libounce's
 * CPU window (console, framebuffer) holds it (hardware session 37:
 * gsvOpenGpu 0x200f3 while the terminal's framebuffer was open). Firefox
 * Existing Switch 2 OunceVK homebrew ports (e.g. libounce window handoff
 * init_gl) present the same way. Pixels: w x h, libnx PIXEL_FORMAT_RGBA_8888
 * byte order (R, G, B, A), row 0 at the top. -1: not available, the caller
 * keeps or reopens its framebuffer. */
int nx2h_gpu_present_open(int w, int h);
uint32_t *nx2h_gpu_present_pixels(void);
int nx2h_gpu_present(void);
int nx2h_gpu_present_busy(void);   /* 1: the main thread is (or was torn) out of a present */
void nx2h_gpu_present_close(void);

#ifdef __cplusplus
}
#endif
#endif
