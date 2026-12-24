/* SPDX-License-Identifier: GPL-2.0-or-later
 * Internal ABI shared by NX2Linux's guest native GPU bridge libraries:
 *   /usr/lib/nx2linux/gpu/libgbm.so.1
 *   /usr/lib/nx2linux/gpu/libGLESv2.so.2
 *   /usr/lib/nx2linux/gpu/libOpenGL.so.0
 *   /usr/lib/nx2linux/gpu/libEGL.so.1
 *
 * Bridges Linux KMS/GBM (KWin 6.8), Wayland EGL (Qt6/QML, KDE Plasma,
 * System Settings, Firefox) and Surfaceless EGL straight into Switch 2's
 * native OunceVK-GL (NVIDIA T239 Ampere) via W^X nx2_hostcall stubs —
 * zero libLLVM (168 MiB), zero libgallium (55 MiB), zero IPC copy.
 */
#ifndef NX2_GPU_BRIDGE_H
#define NX2_GPU_BRIDGE_H

#include <stdint.h>
#include <stddef.h>

#define NX2_SYS_GPU_INFO 0x4e5810L
#define NX2_SYS_GPU_SYM  0x4e5811L

#define NX2_GPU_FLAG_HW_ACCEL (1u << 0)
#define NX2_GPU_FLAG_VULKAN   (1u << 1)
#define NX2_GPU_FLAG_EGL_GLES (1u << 2)
#define NX2_GPU_FLAG_OUNCEVK  (1u << 3)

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

#define NX2_GBM_DEV_MAGIC  0x4e5847424d444556ULL /* "NXGBMDEV" */
#define NX2_GBM_SURF_MAGIC 0x4e5847424d535246ULL /* "NXGBMSRF" */
#define NX2_EGL_IMG_MAGIC  0x4e5845474c494d47ULL /* "NXEGLIMG" */

struct nx2_gbm_bo_info {
	void *vaddr;
	uint32_t width;
	uint32_t height;
	uint32_t pitch;
	uint32_t format;
	uint64_t size;
	uint32_t handle;
};

/* Exported by libgbm.so.1 for libEGL.so.1 */
int nx2_gbm_is_device(const void *ptr);
int nx2_gbm_is_surface(const void *ptr);
/* Each image owns one pinned PRIME mapping. GL siblings retain the image
 * independently of the EGL handle and of the allocating gbm_bo. */
struct nx2_dmabuf;
struct nx2_dmabuf *nx2_gbm_map_dmabuf(int fd, struct nx2_gbm_bo_info *out);
void nx2_gbm_unmap_dmabuf(struct nx2_dmabuf *map);
int nx2_gbm_surface_dims(void *surf, uint32_t *w, uint32_t *h, uint32_t *format);
int nx2_gbm_surface_begin_swap(void *surf, struct nx2_gbm_bo_info *out);
void nx2_gbm_surface_finish_swap(void *surf, int success);

/* Shared EGLImage descriptor passed from libEGL.so.1 into libGLESv2.so.2 */
struct nx2_egl_image {
	uint64_t magic;
	void *vaddr;
	uint32_t width;
	uint32_t height;
	uint32_t pitch;
	uint32_t fourcc;
	uint32_t offset;
	struct nx2_dmabuf *map;
	void (*release)(struct nx2_dmabuf *);
	struct nx2_egl_image *next;
	unsigned refs;
};

void nx2_gl_publish_image(struct nx2_egl_image *image);
int nx2_gl_destroy_image(void *image);
int nx2_gl_register_context(void *ctx, void *share);
void nx2_gl_destroy_context(void *ctx);
void nx2_gl_current_context(void *ctx);

/* Exported by libGLESv2.so.2 for libEGL.so.1 */
int nx2_gl_bridge_init(void);
void *nx2_gl_host_sym(const char *name);
void *nx2_gl_wrap_host_fn(void *host_fn);
void *nx2_gl_get_proc(const char *name);
void nx2_gl_set_default_fbo(uint32_t fbo, uint32_t w, uint32_t h);
int nx2_gl_sync_dmabufs(void);
int nx2_gl_readback_fbo(uint32_t fbo, uint32_t w, uint32_t h,
			void *dst, uint32_t dst_pitch, int flip_y, int swap_rb);
uint32_t nx2_gl_create_backing_fbo(uint32_t w, uint32_t h,
				   uint32_t *out_color_tex, uint32_t *out_ds_rb);
int nx2_gl_resize_backing_fbo(uint32_t fbo, uint32_t color_tex, uint32_t ds_rb, uint32_t w, uint32_t h);
void nx2_gl_destroy_backing_fbo(uint32_t fbo, uint32_t color_tex, uint32_t ds_rb);
/* serial numbers of a context and its share group; 0: none */
struct nx2_gl_owner {
	uint64_t context, group;
};
struct nx2_gl_owner nx2_gl_current_owner(void);
/* the same from any thread: deleted once their context is current again */
void nx2_gl_drop_backing(struct nx2_gl_owner owner, uint32_t fbo, uint32_t color_tex, uint32_t ds_rb);

/* One frame of a window surface. A new window size applies from the first
 * draw call after a swap, never to a picture that is already drawn. */
struct nx2_gl_frame {
	int started;
	void (*begin)(struct nx2_gl_frame *);
};
void nx2_gl_set_frame(struct nx2_gl_frame *frame);

#endif
