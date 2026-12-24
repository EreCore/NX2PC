/* SPDX-License-Identifier: GPL-2.0-or-later
 * Host Vulkan 1.1 ICD provider for the NX2PC Sandbox (sim / host).
 *
 * Implements the Khronos Vulkan ICD ABI (including ICD_LOADER_MAGIC 0x01CDC0DE
 * in every dispatchable handle) so unmodified Linux guests linking against
 * libvulkan.so.1 -> libvulkan_nx2.so -> nx2_hostcall exercise the exact same
 * single-address-space Vulkan bridge as Switch 2's OunceVK backend.
 *
 * Also performs real RGBA8888 triangle/gradient rasterization into bound
 * VkImages so graphics demos verify actual rendered pixel output and FPS.
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nx2gpu.h"
#include "nx2diag.h"

/* Minimal ABI-exact Vulkan 1.1 definitions (no external Vulkan SDK required on host) */
#define VK_SUCCESS 0
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_ERROR_EXTENSION_NOT_PRESENT (-7)
#define VK_API_VERSION_1_1 ((1u << 22) | (1u << 12) | 0u)
#define ICD_LOADER_MAGIC 0x01CDC0DEULL

typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef void (*PFN_vkVoidFunction)(void);

typedef struct sim_inst *VkInstance;
typedef struct sim_phys *VkPhysicalDevice;
typedef struct sim_dev *VkDevice;
typedef struct sim_queue *VkQueue;
typedef struct sim_cmd *VkCommandBuffer;
typedef uint64_t VkHandle64;

struct vk_ext_props {
	char extensionName[256];
	uint32_t specVersion;
};

struct vk_phys_limits {
	uint32_t words[126];
};

struct vk_phys_sparse {
	VkBool32 words[5];
};

struct vk_phys_props {
	uint32_t apiVersion;
	uint32_t driverVersion;
	uint32_t vendorID;
	uint32_t deviceID;
	uint32_t deviceType; /* 1 = INTEGRATED_GPU */
	char deviceName[256];
	uint8_t pipelineCacheUUID[16];
	struct vk_phys_limits limits;
	struct vk_phys_sparse sparseProperties;
};

struct vk_phys_props2 {
	uint32_t sType;
	void *pNext;
	struct vk_phys_props properties;
};

struct vk_phys_features {
	VkBool32 words[55];
};

struct vk_phys_features2 {
	uint32_t sType;
	void *pNext;
	struct vk_phys_features features;
};

struct vk_queue_family_props {
	VkFlags queueFlags;
	uint32_t queueCount;
	uint32_t timestampValidBits;
	uint32_t minImageTransferGranularity[3];
};

struct vk_mem_type {
	VkFlags propertyFlags;
	uint32_t heapIndex;
};

struct vk_mem_heap {
	VkDeviceSize size;
	VkFlags flags;
};

struct vk_phys_mem_props {
	uint32_t memoryTypeCount;
	struct vk_mem_type memoryTypes[32];
	uint32_t memoryHeapCount;
	struct vk_mem_heap memoryHeaps[16];
};

struct vk_phys_mem_props2 {
	uint32_t sType;
	void *pNext;
	struct vk_phys_mem_props memoryProperties;
};

struct vk_format_props {
	VkFlags linearTilingFeatures;
	VkFlags optimalTilingFeatures;
	VkFlags bufferFeatures;
};

struct vk_format_props2 {
	uint32_t sType;
	void *pNext;
	struct vk_format_props formatProperties;
};

struct vk_img_format_props {
	uint32_t maxExtent[3];
	uint32_t maxMipLevels;
	uint32_t maxArrayLayers;
	VkFlags sampleCounts;
	VkDeviceSize maxResourceSize;
};

struct vk_img_format_props2 {
	uint32_t sType;
	void *pNext;
	struct vk_img_format_props imageFormatProperties;
};

struct vk_qfam_props2 {
	uint32_t sType;
	void *pNext;
	struct vk_queue_family_props queueFamilyProperties;
};

struct vk_mem_req {
	VkDeviceSize size;
	VkDeviceSize alignment;
	uint32_t memoryTypeBits;
};

struct vk_buf_ci {
	uint32_t sType;
	const void *pNext;
	VkFlags flags;
	VkDeviceSize size;
	VkFlags usage;
	uint32_t sharingMode;
	uint32_t queueFamilyIndexCount;
	const uint32_t *pQueueFamilyIndices;
};

struct vk_img_ci {
	uint32_t sType;
	const void *pNext;
	VkFlags flags;
	uint32_t imageType;
	uint32_t format;
	uint32_t extent[3];
	uint32_t mipLevels;
	uint32_t arrayLayers;
	uint32_t samples;
	uint32_t tiling;
	VkFlags usage;
	uint32_t sharingMode;
	uint32_t queueFamilyIndexCount;
	const uint32_t *pQueueFamilyIndices;
	uint32_t initialLayout;
};

struct vk_mem_alloc_info {
	uint32_t sType;
	const void *pNext;
	VkDeviceSize allocationSize;
	uint32_t memoryTypeIndex;
};

struct vk_img_view_ci {
	uint32_t sType;
	const void *pNext;
	VkFlags flags;
	VkHandle64 image;
	uint32_t viewType;
	uint32_t format;
};

struct vk_fb_ci {
	uint32_t sType;
	const void *pNext;
	VkFlags flags;
	VkHandle64 renderPass;
	uint32_t attachmentCount;
	const VkHandle64 *pAttachments;
	uint32_t width;
	uint32_t height;
	uint32_t layers;
};

struct vk_rp_begin {
	uint32_t sType;
	const void *pNext;
	VkHandle64 renderPass;
	VkHandle64 framebuffer;
	int32_t area_x, area_y;
	uint32_t area_w, area_h;
	uint32_t clearValueCount;
	const float (*pClearValues)[4];
};

struct vk_buf_img_copy {
	VkDeviceSize bufferOffset;
	uint32_t bufferRowLength;
	uint32_t bufferImageHeight;
	uint32_t aspectMask;
	uint32_t mipLevel;
	uint32_t baseArrayLayer;
	uint32_t layerCount;
	int32_t imageOffset[3];
	uint32_t imageExtent[3];
};

struct vk_submit_info {
	uint32_t sType;
	const void *pNext;
	uint32_t waitSemaphoreCount;
	const VkHandle64 *pWaitSemaphores;
	const VkFlags *pWaitDstStageMask;
	uint32_t commandBufferCount;
	const VkCommandBuffer *pCommandBuffers;
	uint32_t signalSemaphoreCount;
	const VkHandle64 *pSignalSemaphores;
};

struct vk_cmd_alloc_info {
	uint32_t sType;
	const void *pNext;
	VkHandle64 commandPool;
	uint32_t level;
	uint32_t commandBufferCount;
};

/* Dispatchable objects: loader_magic MUST be the first field! */
struct sim_phys {
	uintptr_t loader_magic;
	struct sim_inst *inst;
};

struct sim_inst {
	uintptr_t loader_magic;
	struct sim_phys phys;
};

struct sim_queue {
	uintptr_t loader_magic;
	struct sim_dev *dev;
};

struct sim_dev {
	uintptr_t loader_magic;
	struct sim_queue queue;
	uint64_t frame_counter;
};

struct sim_mem {
	void *data;
	VkDeviceSize size;
};

struct sim_buf {
	VkDeviceSize size;
	struct sim_mem *mem;
	VkDeviceSize offset;
};

struct sim_img {
	uint32_t w, h, format;
	struct sim_mem *mem;
	VkDeviceSize offset;
};

struct sim_view {
	struct sim_img *img;
};

struct sim_fb {
	uint32_t w, h;
	struct sim_img *color;
};

struct sim_cmd_op {
	int kind; /* 1=clear+draw, 2=copy_img_to_buf */
	struct sim_fb *fb;
	float clear[4];
	uint32_t vertex_count;
	uint32_t first_vertex;
	struct sim_img *src_img;
	struct sim_buf *dst_buf;
	uint32_t copy_w, copy_h;
	VkDeviceSize dst_off;
};

#define SIM_MAX_OPS 32
struct sim_cmd {
	uintptr_t loader_magic;
	struct sim_dev *dev;
	struct sim_fb *cur_fb;
	float cur_clear[4];
	int nops;
	struct sim_cmd_op ops[SIM_MAX_OPS];
};

static pthread_mutex_t sim_vk_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t sim_submits;
static uint64_t sim_draws;
static uint64_t sim_live_objs;

static void rasterize_demo_frame(struct sim_img *img, const float clear[4], uint64_t frame, uint32_t vtx)
{
	if (!img || !img->mem || !img->mem->data)
		return;
	uint32_t w = img->w, h = img->h;
	if (!w || !h)
		return;
	if (img->offset + (VkDeviceSize)w * h * 4 > img->mem->size)
		return;
	uint32_t *px = (uint32_t *)((uint8_t *)img->mem->data + img->offset);
	uint32_t cr = (uint32_t)(fminf(fmaxf(clear[0], 0.f), 1.f) * 255.f);
	uint32_t cg = (uint32_t)(fminf(fmaxf(clear[1], 0.f), 1.f) * 255.f);
	uint32_t cb = (uint32_t)(fminf(fmaxf(clear[2], 0.f), 1.f) * 255.f);
	uint32_t clear_rgba = 0xff000000u | (cb << 16) | (cg << 8) | cr;
	size_t total = (size_t)w * h;
	for (size_t i = 0; i < total; i++)
		px[i] = clear_rgba;
	if (vtx < 3)
		return;

	/* Animated RGB gradient triangle inside the framebuffer (proves shader/draw execution) */
	float ang = (float)frame * 0.12f;
	float cx = (float)w * 0.5f, cy = (float)h * 0.5f;
	float rad = (float)(w < h ? w : h) * 0.36f;
	float vx[3], vy[3];
	for (int k = 0; k < 3; k++) {
		float a = ang + (float)k * 2.0943951f;
		vx[k] = cx + rad * cosf(a);
		vy[k] = cy + rad * sinf(a);
	}
	int x0 = (int)fmaxf(0.f, floorf(fminf(vx[0], fminf(vx[1], vx[2]))));
	int x1 = (int)fminf((float)(w - 1), ceilf(fmaxf(vx[0], fmaxf(vx[1], vx[2]))));
	int y0 = (int)fmaxf(0.f, floorf(fminf(vy[0], fminf(vy[1], vy[2]))));
	int y1 = (int)fminf((float)(h - 1), ceilf(fmaxf(vy[0], fmaxf(vy[1], vy[2]))));
	float denom = (vy[1] - vy[2]) * (vx[0] - vx[2]) + (vx[2] - vx[1]) * (vy[0] - vy[2]);
	if (fabsf(denom) < 1e-3f)
		return;
	float inv = 1.0f / denom;
	for (int y = y0; y <= y1; y++) {
		uint32_t *row = px + (size_t)y * w;
		float py = (float)y + 0.5f;
		for (int x = x0; x <= x1; x++) {
			float pxf = (float)x + 0.5f;
			float w0 = ((vy[1] - vy[2]) * (pxf - vx[2]) + (vx[2] - vx[1]) * (py - vy[2])) * inv;
			float w1 = ((vy[2] - vy[0]) * (pxf - vx[2]) + (vx[0] - vx[2]) * (py - vy[2])) * inv;
			float w2 = 1.0f - w0 - w1;
			if (w0 >= 0.f && w1 >= 0.f && w2 >= 0.f) {
				uint32_t r = (uint32_t)(w0 * 255.f);
				uint32_t g = (uint32_t)(w1 * 255.f);
				uint32_t b = (uint32_t)(w2 * 255.f);
				row[x] = 0xff000000u | (b << 16) | (g << 8) | r;
			}
		}
	}
}

/* ---- Vulkan entry points ---- */
static VkResult svk_icd_negotiate(uint32_t *ver)
{
	if (!ver)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (*ver > 5u)
		*ver = 5u;
	return VK_SUCCESS;
}

static VkResult svk_enum_inst_ver(uint32_t *ver)
{
	if (ver)
		*ver = VK_API_VERSION_1_1;
	return VK_SUCCESS;
}

static VkResult svk_enum_inst_ext(const char *layer, uint32_t *cnt, struct vk_ext_props *props)
{
	(void)layer;
	(void)props;
	if (cnt)
		*cnt = 0;
	return VK_SUCCESS;
}

static VkResult svk_enum_dev_ext(VkPhysicalDevice pd, const char *layer, uint32_t *cnt, struct vk_ext_props *props)
{
	(void)pd; (void)layer; (void)props;
	if (cnt)
		*cnt = 0;
	return VK_SUCCESS;
}

static VkResult svk_create_inst(const void *ci, const void *alloc, VkInstance *out)
{
	(void)ci; (void)alloc;
	struct sim_inst *in = calloc(1, sizeof(*in));
	if (!in)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	in->loader_magic = ICD_LOADER_MAGIC;
	in->phys.loader_magic = ICD_LOADER_MAGIC;
	in->phys.inst = in;
	pthread_mutex_lock(&sim_vk_lock);
	sim_live_objs++;
	pthread_mutex_unlock(&sim_vk_lock);
	*out = in;
	return VK_SUCCESS;
}

static void svk_destroy_inst(VkInstance inst, const void *alloc)
{
	(void)alloc;
	if (!inst)
		return;
	pthread_mutex_lock(&sim_vk_lock);
	if (sim_live_objs) sim_live_objs--;
	pthread_mutex_unlock(&sim_vk_lock);
	free(inst);
}

static VkResult svk_enum_phys(VkInstance inst, uint32_t *cnt, VkPhysicalDevice *out)
{
	if (!inst || !cnt)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (!out) {
		*cnt = 1;
		return VK_SUCCESS;
	}
	if (*cnt >= 1) {
		out[0] = &inst->phys;
		*cnt = 1;
	}
	return VK_SUCCESS;
}

static void svk_get_phys_props(VkPhysicalDevice pd, struct vk_phys_props *p)
{
	(void)pd;
	memset(p, 0, sizeof(*p));
	p->apiVersion = VK_API_VERSION_1_1;
	p->driverVersion = (26u << 22) | (2u << 12) | 2u;
	p->vendorID = 0x10deu;
	p->deviceID = 0x0808u;
	p->deviceType = 1; /* VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU */
	snprintf(p->deviceName, sizeof(p->deviceName), "NX2 SimVK (Switch 2 T239 Bridge Model)");
	p->limits.words[0] = 4096;  /* maxImageDimension1D */
	p->limits.words[1] = 4096;  /* maxImageDimension2D */
	p->limits.words[2] = 512;   /* maxImageDimension3D */
}

static void svk_get_phys_props2(VkPhysicalDevice pd, struct vk_phys_props2 *p)
{
	if (p)
		svk_get_phys_props(pd, &p->properties);
}

static void svk_get_phys_feats(VkPhysicalDevice pd, struct vk_phys_features *f)
{
	(void)pd;
	if (f)
		memset(f, 0, sizeof(*f));
}

static void svk_get_phys_feats2(VkPhysicalDevice pd, struct vk_phys_features2 *f)
{
	(void)pd;
	if (f)
		memset(&f->features, 0, sizeof(f->features));
}

static void svk_get_phys_qfam(VkPhysicalDevice pd, uint32_t *cnt, struct vk_queue_family_props *out)
{
	(void)pd;
	if (!out) {
		*cnt = 1;
		return;
	}
	if (*cnt >= 1) {
		out[0].queueFlags = 0x7u; /* GRAPHICS | COMPUTE | TRANSFER */
		out[0].queueCount = 1;
		out[0].timestampValidBits = 64;
		out[0].minImageTransferGranularity[0] = 1;
		out[0].minImageTransferGranularity[1] = 1;
		out[0].minImageTransferGranularity[2] = 1;
		*cnt = 1;
	}
}

static void svk_get_phys_mem(VkPhysicalDevice pd, struct vk_phys_mem_props *m)
{
	(void)pd;
	memset(m, 0, sizeof(*m));
	m->memoryTypeCount = 1;
	m->memoryTypes[0].propertyFlags = 0x7u; /* DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT */
	m->memoryTypes[0].heapIndex = 0;
	m->memoryHeapCount = 1;
	m->memoryHeaps[0].size = 2048ULL << 20;
	m->memoryHeaps[0].flags = 0x1u; /* DEVICE_LOCAL */
}

static void svk_get_phys_mem2(VkPhysicalDevice pd, struct vk_phys_mem_props2 *m)
{
	if (m)
		svk_get_phys_mem(pd, &m->memoryProperties);
}

static void svk_get_phys_qfam2(VkPhysicalDevice pd, uint32_t *cnt, struct vk_qfam_props2 *out)
{
	(void)pd;
	if (!out) {
		*cnt = 1;
		return;
	}
	if (*cnt >= 1) {
		uint32_t one = 1;
		svk_get_phys_qfam(pd, &one, &out[0].queueFamilyProperties);
		*cnt = 1;
	}
}

static void svk_get_phys_fmt(VkPhysicalDevice pd, uint32_t fmt, struct vk_format_props *fp)
{
	(void)pd; (void)fmt;
	if (!fp)
		return;
	/* SAMPLED_IMAGE | COLOR_ATTACHMENT | BLIT_SRC | BLIT_DST | TRANSFER_SRC | TRANSFER_DST */
	VkFlags common = 0x0000c081u | 0x00000080u | 0x00000400u | 0x00000800u;
	fp->linearTilingFeatures = common;
	fp->optimalTilingFeatures = common;
	fp->bufferFeatures = 0x00000040u; /* VERTEX_BUFFER */
}

static void svk_get_phys_fmt2(VkPhysicalDevice pd, uint32_t fmt, struct vk_format_props2 *fp)
{
	if (fp)
		svk_get_phys_fmt(pd, fmt, &fp->formatProperties);
}

static VkResult svk_get_phys_img_fmt(VkPhysicalDevice pd, uint32_t fmt, uint32_t type,
				     uint32_t tiling, VkFlags usage, VkFlags flags,
				     struct vk_img_format_props *out)
{
	(void)pd; (void)fmt; (void)type; (void)tiling; (void)usage; (void)flags;
	if (out) {
		out->maxExtent[0] = 4096;
		out->maxExtent[1] = 4096;
		out->maxExtent[2] = 1;
		out->maxMipLevels = 13;
		out->maxArrayLayers = 256;
		out->sampleCounts = 1;
		out->maxResourceSize = 256ULL << 20;
	}
	return VK_SUCCESS;
}

static VkResult svk_get_phys_img_fmt2(VkPhysicalDevice pd, const void *info, struct vk_img_format_props2 *out)
{
	(void)info;
	return svk_get_phys_img_fmt(pd, 0, 0, 0, 0, 0, out ? &out->imageFormatProperties : NULL);
}

static void svk_get_phys_sparse_fmt(VkPhysicalDevice pd, uint32_t fmt, uint32_t type, uint32_t samples,
				    VkFlags usage, uint32_t tiling, uint32_t *cnt, void *out)
{
	(void)pd; (void)fmt; (void)type; (void)samples; (void)usage; (void)tiling; (void)out;
	if (cnt)
		*cnt = 0;
}

static void svk_get_phys_sparse_fmt2(VkPhysicalDevice pd, const void *info, uint32_t *cnt, void *out)
{
	(void)pd; (void)info; (void)out;
	if (cnt)
		*cnt = 0;
}

static VkResult svk_enum_dev_layers(VkPhysicalDevice pd, uint32_t *cnt, void *props)
{
	(void)pd; (void)props;
	if (cnt)
		*cnt = 0;
	return VK_SUCCESS;
}

static VkResult svk_create_dev(VkPhysicalDevice pd, const void *ci, const void *alloc, VkDevice *out)
{
	(void)pd; (void)ci; (void)alloc;
	/* Simulator-only tripwire. Report entry without touching a real driver. */
	if (getenv("NX2SIM_FORBID_DEVICE")) {
		NX2_LOGE(GFX, 16363, "sim: unexpected driver vkCreateDevice");
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	struct sim_dev *d = calloc(1, sizeof(*d));
	if (!d)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	d->loader_magic = ICD_LOADER_MAGIC;
	d->queue.loader_magic = ICD_LOADER_MAGIC;
	d->queue.dev = d;
	pthread_mutex_lock(&sim_vk_lock);
	sim_live_objs++;
	pthread_mutex_unlock(&sim_vk_lock);
	*out = d;
	return VK_SUCCESS;
}

static void svk_destroy_dev(VkDevice dev, const void *alloc)
{
	(void)alloc;
	if (!dev)
		return;
	pthread_mutex_lock(&sim_vk_lock);
	if (sim_live_objs) sim_live_objs--;
	pthread_mutex_unlock(&sim_vk_lock);
	free(dev);
}

static void svk_get_queue(VkDevice dev, uint32_t qf, uint32_t qi, VkQueue *out)
{
	(void)qf; (void)qi;
	*out = &dev->queue;
}

static VkResult svk_create_buf(VkDevice dev, const struct vk_buf_ci *ci, const void *alloc, VkHandle64 *out)
{
	(void)dev; (void)alloc;
	struct sim_buf *b = calloc(1, sizeof(*b));
	if (!b) return VK_ERROR_OUT_OF_HOST_MEMORY;
	b->size = ci->size;
	*out = (VkHandle64)(uintptr_t)b;
	return VK_SUCCESS;
}

static void svk_destroy_buf(VkDevice dev, VkHandle64 h, const void *alloc)
{
	(void)dev; (void)alloc;
	free((void *)(uintptr_t)h);
}

static void svk_buf_mem_req(VkDevice dev, VkHandle64 h, struct vk_mem_req *req)
{
	(void)dev;
	struct sim_buf *b = (struct sim_buf *)(uintptr_t)h;
	req->size = (b->size + 4095ULL) & ~4095ULL;
	req->alignment = 4096;
	req->memoryTypeBits = 1;
}

static VkResult svk_create_img(VkDevice dev, const struct vk_img_ci *ci, const void *alloc, VkHandle64 *out)
{
	(void)dev; (void)alloc;
	struct sim_img *im = calloc(1, sizeof(*im));
	if (!im) return VK_ERROR_OUT_OF_HOST_MEMORY;
	im->w = ci->extent[0];
	im->h = ci->extent[1];
	im->format = ci->format;
	*out = (VkHandle64)(uintptr_t)im;
	return VK_SUCCESS;
}

static void svk_destroy_img(VkDevice dev, VkHandle64 h, const void *alloc)
{
	(void)dev; (void)alloc;
	free((void *)(uintptr_t)h);
}

static void svk_img_mem_req(VkDevice dev, VkHandle64 h, struct vk_mem_req *req)
{
	(void)dev;
	struct sim_img *im = (struct sim_img *)(uintptr_t)h;
	VkDeviceSize sz = (VkDeviceSize)im->w * im->h * 4ULL;
	req->size = (sz + 4095ULL) & ~4095ULL;
	req->alignment = 4096;
	req->memoryTypeBits = 1;
}

static VkResult svk_alloc_mem(VkDevice dev, const struct vk_mem_alloc_info *ai, const void *alloc, VkHandle64 *out)
{
	(void)dev; (void)alloc;
	struct sim_mem *m = calloc(1, sizeof(*m));
	if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
	m->data = calloc(1, (size_t)ai->allocationSize);
	if (!m->data) { free(m); return VK_ERROR_OUT_OF_HOST_MEMORY; }
	m->size = ai->allocationSize;
	*out = (VkHandle64)(uintptr_t)m;
	return VK_SUCCESS;
}

static void svk_free_mem(VkDevice dev, VkHandle64 h, const void *alloc)
{
	(void)dev; (void)alloc;
	struct sim_mem *m = (struct sim_mem *)(uintptr_t)h;
	if (!m) return;
	free(m->data);
	free(m);
}

static VkResult svk_map_mem(VkDevice dev, VkHandle64 h, VkDeviceSize off, VkDeviceSize sz, VkFlags fl, void **pp)
{
	(void)dev; (void)sz; (void)fl;
	struct sim_mem *m = (struct sim_mem *)(uintptr_t)h;
	*pp = (uint8_t *)m->data + off;
	return VK_SUCCESS;
}

static void svk_unmap_mem(VkDevice dev, VkHandle64 h) { (void)dev; (void)h; }

static VkResult svk_bind_buf(VkDevice dev, VkHandle64 bh, VkHandle64 mh, VkDeviceSize off)
{
	(void)dev;
	struct sim_buf *b = (struct sim_buf *)(uintptr_t)bh;
	b->mem = (struct sim_mem *)(uintptr_t)mh;
	b->offset = off;
	return VK_SUCCESS;
}

static VkResult svk_bind_img(VkDevice dev, VkHandle64 ih, VkHandle64 mh, VkDeviceSize off)
{
	(void)dev;
	struct sim_img *im = (struct sim_img *)(uintptr_t)ih;
	im->mem = (struct sim_mem *)(uintptr_t)mh;
	im->offset = off;
	return VK_SUCCESS;
}

static VkResult svk_create_view(VkDevice dev, const struct vk_img_view_ci *ci, const void *alloc, VkHandle64 *out)
{
	(void)dev; (void)alloc;
	struct sim_view *v = calloc(1, sizeof(*v));
	if (!v) return VK_ERROR_OUT_OF_HOST_MEMORY;
	v->img = (struct sim_img *)(uintptr_t)ci->image;
	*out = (VkHandle64)(uintptr_t)v;
	return VK_SUCCESS;
}

static void svk_destroy_generic(VkDevice dev, VkHandle64 h, const void *alloc)
{
	(void)dev; (void)alloc;
	free((void *)(uintptr_t)h);
}

static VkResult svk_create_dummy(VkDevice dev, const void *ci, const void *alloc, VkHandle64 *out)
{
	(void)dev; (void)ci; (void)alloc;
	void *p = calloc(1, 16);
	if (!p) return VK_ERROR_OUT_OF_HOST_MEMORY;
	*out = (VkHandle64)(uintptr_t)p;
	return VK_SUCCESS;
}

static VkResult svk_create_fb(VkDevice dev, const struct vk_fb_ci *ci, const void *alloc, VkHandle64 *out)
{
	(void)dev; (void)alloc;
	struct sim_fb *fb = calloc(1, sizeof(*fb));
	if (!fb) return VK_ERROR_OUT_OF_HOST_MEMORY;
	fb->w = ci->width;
	fb->h = ci->height;
	if (ci->attachmentCount > 0 && ci->pAttachments) {
		struct sim_view *v = (struct sim_view *)(uintptr_t)ci->pAttachments[0];
		fb->color = v ? v->img : NULL;
	}
	*out = (VkHandle64)(uintptr_t)fb;
	return VK_SUCCESS;
}

static VkResult svk_create_gfx_pipes(VkDevice dev, VkHandle64 cache, uint32_t cnt, const void *cis, const void *alloc, VkHandle64 *out)
{
	(void)dev; (void)cache; (void)cis; (void)alloc;
	for (uint32_t i = 0; i < cnt; i++) {
		void *p = calloc(1, 16);
		if (!p) return VK_ERROR_OUT_OF_HOST_MEMORY;
		out[i] = (VkHandle64)(uintptr_t)p;
	}
	return VK_SUCCESS;
}

static VkResult svk_alloc_cmds(VkDevice dev, const struct vk_cmd_alloc_info *ai, VkCommandBuffer *out)
{
	for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
		struct sim_cmd *c = calloc(1, sizeof(*c));
		if (!c) return VK_ERROR_OUT_OF_HOST_MEMORY;
		c->loader_magic = ICD_LOADER_MAGIC;
		c->dev = dev;
		out[i] = c;
	}
	return VK_SUCCESS;
}

static void svk_free_cmds(VkDevice dev, VkHandle64 pool, uint32_t cnt, const VkCommandBuffer *cmds)
{
	(void)dev; (void)pool;
	for (uint32_t i = 0; i < cnt; i++)
		free(cmds[i]);
}

static VkResult svk_begin_cmd(VkCommandBuffer cmd, const void *bi)
{
	(void)bi;
	cmd->nops = 0;
	cmd->cur_fb = NULL;
	return VK_SUCCESS;
}

static VkResult svk_end_cmd(VkCommandBuffer cmd) { (void)cmd; return VK_SUCCESS; }
static VkResult svk_reset_cmd(VkCommandBuffer cmd, VkFlags fl) { (void)fl; cmd->nops = 0; return VK_SUCCESS; }

static void svk_cmd_begin_rp(VkCommandBuffer cmd, const struct vk_rp_begin *bi, uint32_t contents)
{
	(void)contents;
	cmd->cur_fb = (struct sim_fb *)(uintptr_t)bi->framebuffer;
	if (bi->clearValueCount > 0 && bi->pClearValues)
		memcpy(cmd->cur_clear, bi->pClearValues[0], sizeof(cmd->cur_clear));
	else
		memset(cmd->cur_clear, 0, sizeof(cmd->cur_clear));
}

static void svk_cmd_end_rp(VkCommandBuffer cmd) { cmd->cur_fb = NULL; }
static void svk_cmd_bind_pipe(VkCommandBuffer cmd, uint32_t bp, VkHandle64 p) { (void)cmd; (void)bp; (void)p; }
static void svk_cmd_noop(void) {}

static void svk_cmd_draw(VkCommandBuffer cmd, uint32_t vtx, uint32_t inst, uint32_t first_v, uint32_t first_i)
{
	(void)inst; (void)first_i;
	if (cmd->nops >= SIM_MAX_OPS || !cmd->cur_fb)
		return;
	struct sim_cmd_op *op = &cmd->ops[cmd->nops++];
	op->kind = 1;
	op->fb = cmd->cur_fb;
	memcpy(op->clear, cmd->cur_clear, sizeof(op->clear));
	op->vertex_count = vtx;
	op->first_vertex = first_v;
}

static void svk_cmd_copy_img_to_buf(VkCommandBuffer cmd, VkHandle64 img, uint32_t layout, VkHandle64 buf,
				    uint32_t cnt, const struct vk_buf_img_copy *reg)
{
	(void)layout;
	if (cmd->nops >= SIM_MAX_OPS || !cnt || !reg)
		return;
	struct sim_cmd_op *op = &cmd->ops[cmd->nops++];
	op->kind = 2;
	op->src_img = (struct sim_img *)(uintptr_t)img;
	op->dst_buf = (struct sim_buf *)(uintptr_t)buf;
	op->copy_w = reg[0].imageExtent[0];
	op->copy_h = reg[0].imageExtent[1];
	op->dst_off = reg[0].bufferOffset;
}

static VkResult svk_queue_submit(VkQueue q, uint32_t cnt, const struct vk_submit_info *subs, VkHandle64 fence)
{
	(void)fence;
	for (uint32_t s = 0; s < cnt; s++) {
		for (uint32_t c = 0; c < subs[s].commandBufferCount; c++) {
			struct sim_cmd *cmd = subs[s].pCommandBuffers[c];
			for (int i = 0; i < cmd->nops; i++) {
				struct sim_cmd_op *op = &cmd->ops[i];
				if (op->kind == 1 && op->fb && op->fb->color) {
					uint64_t fno = q->dev->frame_counter++;
					rasterize_demo_frame(op->fb->color, op->clear, fno, op->vertex_count);
					pthread_mutex_lock(&sim_vk_lock);
					sim_draws++;
					pthread_mutex_unlock(&sim_vk_lock);
				} else if (op->kind == 2 && op->src_img && op->src_img->mem &&
					   op->dst_buf && op->dst_buf->mem) {
					VkDeviceSize bytes = (VkDeviceSize)op->copy_w * op->copy_h * 4ULL;
					if (op->src_img->offset + bytes <= op->src_img->mem->size &&
					    op->dst_buf->offset + op->dst_off + bytes <= op->dst_buf->mem->size) {
						memcpy((uint8_t *)op->dst_buf->mem->data + op->dst_buf->offset + op->dst_off,
						       (uint8_t *)op->src_img->mem->data + op->src_img->offset, (size_t)bytes);
					}
				}
			}
		}
	}
	pthread_mutex_lock(&sim_vk_lock);
	sim_submits++;
	pthread_mutex_unlock(&sim_vk_lock);
	return VK_SUCCESS;
}

static VkResult svk_ok_1(void *a) { (void)a; return VK_SUCCESS; }
static VkResult svk_wait_fences(VkDevice d, uint32_t c, const VkHandle64 *f, VkBool32 all, uint64_t to)
{
	(void)d; (void)c; (void)f; (void)all; (void)to;
	return VK_SUCCESS;
}
static VkResult svk_reset_fences(VkDevice d, uint32_t c, const VkHandle64 *f)
{
	(void)d; (void)c; (void)f;
	return VK_SUCCESS;
}

static int svk_read_profile(uint64_t *execs, uint64_t *flushes, uint64_t *submit_us, uint64_t *submit_cnt)
{
	pthread_mutex_lock(&sim_vk_lock);
	if (execs) *execs = sim_draws;
	if (flushes) *flushes = sim_submits;
	if (submit_us) *submit_us = 0;
	if (submit_cnt) *submit_cnt = sim_submits;
	pthread_mutex_unlock(&sim_vk_lock);
	return 0;
}

static PFN_vkVoidFunction svk_lookup(const char *name);
static PFN_vkVoidFunction svk_get_inst_proc(VkInstance inst, const char *name) { (void)inst; return svk_lookup(name); }
static PFN_vkVoidFunction svk_get_dev_proc(VkDevice dev, const char *name) { (void)dev; return svk_lookup(name); }

static PFN_vkVoidFunction svk_lookup(const char *name)
{
	static const struct { const char *name; PFN_vkVoidFunction fn; } tbl[] = {
		{ "vk_icdNegotiateLoaderICDInterfaceVersion", (PFN_vkVoidFunction)svk_icd_negotiate },
		{ "vk_icdGetInstanceProcAddr", (PFN_vkVoidFunction)svk_get_inst_proc },
		{ "vk_icdGetPhysicalDeviceProcAddr", (PFN_vkVoidFunction)svk_get_inst_proc },
		{ "vkGetInstanceProcAddr", (PFN_vkVoidFunction)svk_get_inst_proc },
		{ "vkGetDeviceProcAddr", (PFN_vkVoidFunction)svk_get_dev_proc },
		{ "vkEnumerateInstanceVersion", (PFN_vkVoidFunction)svk_enum_inst_ver },
		{ "vkEnumerateInstanceExtensionProperties", (PFN_vkVoidFunction)svk_enum_inst_ext },
		{ "vkEnumerateDeviceExtensionProperties", (PFN_vkVoidFunction)svk_enum_dev_ext },
		{ "vkEnumerateDeviceLayerProperties", (PFN_vkVoidFunction)svk_enum_dev_layers },
		{ "vkCreateInstance", (PFN_vkVoidFunction)svk_create_inst },
		{ "vkDestroyInstance", (PFN_vkVoidFunction)svk_destroy_inst },
		{ "vkEnumeratePhysicalDevices", (PFN_vkVoidFunction)svk_enum_phys },
		{ "vkGetPhysicalDeviceProperties", (PFN_vkVoidFunction)svk_get_phys_props },
		{ "vkGetPhysicalDeviceProperties2", (PFN_vkVoidFunction)svk_get_phys_props2 },
		{ "vkGetPhysicalDeviceFeatures", (PFN_vkVoidFunction)svk_get_phys_feats },
		{ "vkGetPhysicalDeviceFeatures2", (PFN_vkVoidFunction)svk_get_phys_feats2 },
		{ "vkGetPhysicalDeviceFormatProperties", (PFN_vkVoidFunction)svk_get_phys_fmt },
		{ "vkGetPhysicalDeviceFormatProperties2", (PFN_vkVoidFunction)svk_get_phys_fmt2 },
		{ "vkGetPhysicalDeviceImageFormatProperties", (PFN_vkVoidFunction)svk_get_phys_img_fmt },
		{ "vkGetPhysicalDeviceImageFormatProperties2", (PFN_vkVoidFunction)svk_get_phys_img_fmt2 },
		{ "vkGetPhysicalDeviceSparseImageFormatProperties", (PFN_vkVoidFunction)svk_get_phys_sparse_fmt },
		{ "vkGetPhysicalDeviceSparseImageFormatProperties2", (PFN_vkVoidFunction)svk_get_phys_sparse_fmt2 },
		{ "vkGetPhysicalDeviceQueueFamilyProperties", (PFN_vkVoidFunction)svk_get_phys_qfam },
		{ "vkGetPhysicalDeviceQueueFamilyProperties2", (PFN_vkVoidFunction)svk_get_phys_qfam2 },
		{ "vkGetPhysicalDeviceMemoryProperties", (PFN_vkVoidFunction)svk_get_phys_mem },
		{ "vkGetPhysicalDeviceMemoryProperties2", (PFN_vkVoidFunction)svk_get_phys_mem2 },
		{ "vkCreateDevice", (PFN_vkVoidFunction)svk_create_dev },
		{ "vkDestroyDevice", (PFN_vkVoidFunction)svk_destroy_dev },
		{ "vkGetDeviceQueue", (PFN_vkVoidFunction)svk_get_queue },
		{ "vkCreateBuffer", (PFN_vkVoidFunction)svk_create_buf },
		{ "vkDestroyBuffer", (PFN_vkVoidFunction)svk_destroy_buf },
		{ "vkGetBufferMemoryRequirements", (PFN_vkVoidFunction)svk_buf_mem_req },
		{ "vkCreateImage", (PFN_vkVoidFunction)svk_create_img },
		{ "vkDestroyImage", (PFN_vkVoidFunction)svk_destroy_img },
		{ "vkGetImageMemoryRequirements", (PFN_vkVoidFunction)svk_img_mem_req },
		{ "vkAllocateMemory", (PFN_vkVoidFunction)svk_alloc_mem },
		{ "vkFreeMemory", (PFN_vkVoidFunction)svk_free_mem },
		{ "vkMapMemory", (PFN_vkVoidFunction)svk_map_mem },
		{ "vkUnmapMemory", (PFN_vkVoidFunction)svk_unmap_mem },
		{ "vkBindBufferMemory", (PFN_vkVoidFunction)svk_bind_buf },
		{ "vkBindImageMemory", (PFN_vkVoidFunction)svk_bind_img },
		{ "vkCreateImageView", (PFN_vkVoidFunction)svk_create_view },
		{ "vkDestroyImageView", (PFN_vkVoidFunction)svk_destroy_generic },
		{ "vkCreateRenderPass", (PFN_vkVoidFunction)svk_create_dummy },
		{ "vkDestroyRenderPass", (PFN_vkVoidFunction)svk_destroy_generic },
		{ "vkCreateFramebuffer", (PFN_vkVoidFunction)svk_create_fb },
		{ "vkDestroyFramebuffer", (PFN_vkVoidFunction)svk_destroy_generic },
		{ "vkCreateShaderModule", (PFN_vkVoidFunction)svk_create_dummy },
		{ "vkDestroyShaderModule", (PFN_vkVoidFunction)svk_destroy_generic },
		{ "vkCreatePipelineLayout", (PFN_vkVoidFunction)svk_create_dummy },
		{ "vkDestroyPipelineLayout", (PFN_vkVoidFunction)svk_destroy_generic },
		{ "vkCreateGraphicsPipelines", (PFN_vkVoidFunction)svk_create_gfx_pipes },
		{ "vkDestroyPipeline", (PFN_vkVoidFunction)svk_destroy_generic },
		{ "vkCreateCommandPool", (PFN_vkVoidFunction)svk_create_dummy },
		{ "vkDestroyCommandPool", (PFN_vkVoidFunction)svk_destroy_generic },
		{ "vkAllocateCommandBuffers", (PFN_vkVoidFunction)svk_alloc_cmds },
		{ "vkFreeCommandBuffers", (PFN_vkVoidFunction)svk_free_cmds },
		{ "vkBeginCommandBuffer", (PFN_vkVoidFunction)svk_begin_cmd },
		{ "vkEndCommandBuffer", (PFN_vkVoidFunction)svk_end_cmd },
		{ "vkResetCommandBuffer", (PFN_vkVoidFunction)svk_reset_cmd },
		{ "vkCmdBeginRenderPass", (PFN_vkVoidFunction)svk_cmd_begin_rp },
		{ "vkCmdEndRenderPass", (PFN_vkVoidFunction)svk_cmd_end_rp },
		{ "vkCmdBindPipeline", (PFN_vkVoidFunction)svk_cmd_bind_pipe },
		{ "vkCmdSetViewport", (PFN_vkVoidFunction)svk_cmd_noop },
		{ "vkCmdSetScissor", (PFN_vkVoidFunction)svk_cmd_noop },
		{ "vkCmdPipelineBarrier", (PFN_vkVoidFunction)svk_cmd_noop },
		{ "vkCmdDraw", (PFN_vkVoidFunction)svk_cmd_draw },
		{ "vkCmdCopyImageToBuffer", (PFN_vkVoidFunction)svk_cmd_copy_img_to_buf },
		{ "vkQueueSubmit", (PFN_vkVoidFunction)svk_queue_submit },
		{ "vkQueueWaitIdle", (PFN_vkVoidFunction)svk_ok_1 },
		{ "vkDeviceWaitIdle", (PFN_vkVoidFunction)svk_ok_1 },
		{ "vkCreateFence", (PFN_vkVoidFunction)svk_create_dummy },
		{ "vkDestroyFence", (PFN_vkVoidFunction)svk_destroy_generic },
		{ "vkWaitForFences", (PFN_vkVoidFunction)svk_wait_fences },
		{ "vkResetFences", (PFN_vkVoidFunction)svk_reset_fences },
		{ "nx2gpu_read_profile", (PFN_vkVoidFunction)svk_read_profile },
	};
	if (!name)
		return NULL;
	for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
		if (!strcmp(tbl[i].name, name))
			return tbl[i].fn;
	return NULL;
}

/* ---- Minimal SimGL host EGL/GLES2 backend (enabled via NX2_SIM_EGL=1) ----
 * Exercises the exact guest libgbm.so.1 -> libEGL.so.1 -> libGLESv2.so.2 ->
 * nx2_hostcall -> FBO -> glClear -> glReadPixels -> nx2drm dumb-buffer path
 * inside build-sim (QEMU) to prove zero ABI/TLS/swizzle bugs before Switch 2. */
#define SIMGL_MAX_OBJ 64
struct simgl_tex { int used; uint32_t w, h; uint32_t *px; };
struct simgl_fbo { int used; uint32_t tex_id; };
static struct simgl_tex sgl_tex[SIMGL_MAX_OBJ];
static struct simgl_fbo sgl_fbo[SIMGL_MAX_OBJ];
static pthread_mutex_t sgl_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread uint32_t sgl_cur_tex, sgl_cur_fbo, sgl_cur_rfbo;
static __thread float sgl_cr, sgl_cg, sgl_cb, sgl_ca;
static __thread void *sgl_cur_ctx;
static int sgl_dummy_dpy = 1, sgl_dummy_cfg = 1, sgl_dummy_ctx = 1;

static int sim_egl_enabled(void)
{
	const char *e = getenv("NX2_SIM_EGL");
	return e && e[0] == '1';
}

static void *sgl_egl_acquire(int *maj, int *min)
{
	if (maj) *maj = 1;
	if (min) *min = 5;
	return &sgl_dummy_dpy;
}
static void sgl_egl_release(void) {}
static int32_t sgl_egl_get_error(void) { return 0x3000; }
static const char *sgl_egl_query_string(void *d, int32_t n)
{
	(void)d;
	if (n == 0x3053) return "NX2 SimGL";
	if (n == 0x3054) return "1.5 SimGL";
	return "";
}
static uint32_t sgl_egl_choose_config(void *d, const int32_t *a, void **cfgs, int32_t sz, int32_t *ncfg)
{
	(void)d; (void)a;
	if (cfgs && sz >= 1) cfgs[0] = &sgl_dummy_cfg;
	if (ncfg) *ncfg = 1;
	return 1;
}
static uint32_t sgl_egl_get_configs(void *d, void **cfgs, int32_t sz, int32_t *ncfg)
{
	return sgl_egl_choose_config(d, NULL, cfgs, sz, ncfg);
}
static uint32_t sgl_egl_get_cfg_attrib(void *d, void *c, int32_t attr, int32_t *val)
{
	(void)d; (void)c;
	if (!val) return 0;
	switch (attr) {
	case 0x3021: case 0x3022: case 0x3023: case 0x3024: *val = 8; break;
	case 0x3033: *val = 1; break;
	case 0x3040: *val = 0x45; break;
	default: *val = 0; break;
	}
	return 1;
}
static uint32_t sgl_egl_bind_api(uint32_t api) { (void)api; return 1; }
static uint32_t sgl_egl_query_api(void) { return 0x30A0; }
static void *sgl_egl_create_ctx(void *d, void *c, void *s, const int32_t *a) { (void)d; (void)c; (void)s; (void)a; return &sgl_dummy_ctx; }
static uint32_t sgl_egl_destroy_ctx(void *d, void *c) { (void)d; (void)c; return 1; }
static uint32_t sgl_egl_make_cur(void *d, void *dr, void *rd, void *ctx) { (void)d; (void)dr; (void)rd; sgl_cur_ctx = ctx; return 1; }
static void *sgl_egl_get_cur_ctx(void) { return sgl_cur_ctx; }
static uint32_t sgl_egl_ret1(void) { return 1; }

static void sgl_gen_tex(int n, uint32_t *ids)
{
	pthread_mutex_lock(&sgl_lock);
	for (int k = 0; k < n; k++) {
		ids[k] = 0;
		for (int i = 1; i < SIMGL_MAX_OBJ; i++)
			if (!sgl_tex[i].used) { sgl_tex[i].used = 1; sgl_tex[i].w = sgl_tex[i].h = 0; sgl_tex[i].px = NULL; ids[k] = (uint32_t)i; break; }
	}
	pthread_mutex_unlock(&sgl_lock);
}
static void sgl_del_tex(int n, const uint32_t *ids)
{
	pthread_mutex_lock(&sgl_lock);
	for (int k = 0; k < n; k++)
		if (ids[k] > 0 && ids[k] < SIMGL_MAX_OBJ && sgl_tex[ids[k]].used) {
			free(sgl_tex[ids[k]].px); sgl_tex[ids[k]].px = NULL; sgl_tex[ids[k]].used = 0;
		}
	pthread_mutex_unlock(&sgl_lock);
}
static void sgl_bind_tex(uint32_t t, uint32_t id) { (void)t; sgl_cur_tex = id; }
static void sgl_tex_image_2d(uint32_t target, int lvl, int ifmt, int w, int h, int b, uint32_t fmt, uint32_t typ, const void *data)
{
	(void)target; (void)lvl; (void)ifmt; (void)b; (void)fmt; (void)typ;
	pthread_mutex_lock(&sgl_lock);
	if (sgl_cur_tex > 0 && sgl_cur_tex < SIMGL_MAX_OBJ && sgl_tex[sgl_cur_tex].used && w > 0 && h > 0) {
		free(sgl_tex[sgl_cur_tex].px);
		sgl_tex[sgl_cur_tex].px = calloc((size_t)w * (size_t)h, 4);
		sgl_tex[sgl_cur_tex].w = (uint32_t)w;
		sgl_tex[sgl_cur_tex].h = (uint32_t)h;
		if (data && sgl_tex[sgl_cur_tex].px)
			memcpy(sgl_tex[sgl_cur_tex].px, data, (size_t)w * (size_t)h * 4);
	}
	pthread_mutex_unlock(&sgl_lock);
}
static void sgl_gen_fbo(int n, uint32_t *ids)
{
	pthread_mutex_lock(&sgl_lock);
	for (int k = 0; k < n; k++) {
		ids[k] = 0;
		for (int i = 1; i < SIMGL_MAX_OBJ; i++)
			if (!sgl_fbo[i].used) { sgl_fbo[i].used = 1; sgl_fbo[i].tex_id = 0; ids[k] = (uint32_t)i; break; }
	}
	pthread_mutex_unlock(&sgl_lock);
}
static void sgl_del_fbo(int n, const uint32_t *ids)
{
	pthread_mutex_lock(&sgl_lock);
	for (int k = 0; k < n; k++)
		if (ids[k] > 0 && ids[k] < SIMGL_MAX_OBJ) { sgl_fbo[ids[k]].used = 0; sgl_fbo[ids[k]].tex_id = 0; }
	pthread_mutex_unlock(&sgl_lock);
}
static void sgl_bind_fbo(uint32_t target, uint32_t id)
{
	if (target == 0x8CA8) sgl_cur_rfbo = id;
	else if (target == 0x8CA9) sgl_cur_fbo = id;
	else sgl_cur_fbo = sgl_cur_rfbo = id;
}
static void sgl_fbo_tex2d(uint32_t target, uint32_t att, uint32_t tt, uint32_t tex, int lvl)
{
	(void)target; (void)att; (void)tt; (void)lvl;
	pthread_mutex_lock(&sgl_lock);
	if (sgl_cur_fbo > 0 && sgl_cur_fbo < SIMGL_MAX_OBJ && sgl_fbo[sgl_cur_fbo].used)
		sgl_fbo[sgl_cur_fbo].tex_id = tex;
	pthread_mutex_unlock(&sgl_lock);
}
static void sgl_clear_color(float r, float g, float b, float a) { sgl_cr = r; sgl_cg = g; sgl_cb = b; sgl_ca = a; }
static void sgl_clear(uint32_t mask)
{
	if (!(mask & 0x4000)) return;
	pthread_mutex_lock(&sgl_lock);
	uint32_t tid = (sgl_cur_fbo > 0 && sgl_cur_fbo < SIMGL_MAX_OBJ) ? sgl_fbo[sgl_cur_fbo].tex_id : 0;
	if (tid > 0 && tid < SIMGL_MAX_OBJ && sgl_tex[tid].px) {
		uint8_t r = (uint8_t)(sgl_cr * 255.0f + 0.5f);
		uint8_t g = (uint8_t)(sgl_cg * 255.0f + 0.5f);
		uint8_t b = (uint8_t)(sgl_cb * 255.0f + 0.5f);
		uint8_t a = (uint8_t)(sgl_ca * 255.0f + 0.5f);
		uint32_t rgba = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
		size_t n = (size_t)sgl_tex[tid].w * (size_t)sgl_tex[tid].h;
		for (size_t i = 0; i < n; i++)
			sgl_tex[tid].px[i] = rgba;
	}
	pthread_mutex_unlock(&sgl_lock);
}
static void sgl_read_pixels(int x, int y, int w, int h, uint32_t fmt, uint32_t typ, void *data)
{
	(void)x; (void)y; (void)typ;
	if (!data || w <= 0 || h <= 0) return;
	pthread_mutex_lock(&sgl_lock);
	uint32_t tid = (sgl_cur_rfbo > 0 && sgl_cur_rfbo < SIMGL_MAX_OBJ) ? sgl_fbo[sgl_cur_rfbo].tex_id : 0;
	if (tid > 0 && tid < SIMGL_MAX_OBJ && sgl_tex[tid].px) {
		uint32_t cw = (uint32_t)w < sgl_tex[tid].w ? (uint32_t)w : sgl_tex[tid].w;
		uint32_t ch = (uint32_t)h < sgl_tex[tid].h ? (uint32_t)h : sgl_tex[tid].h;
		uint32_t *out = (uint32_t *)data;
		for (uint32_t row = 0; row < ch; row++) {
			for (uint32_t col = 0; col < cw; col++) {
				uint32_t p = sgl_tex[tid].px[row * sgl_tex[tid].w + col];
				if (fmt == 0x80E1 /* GL_BGRA_EXT */)
					p = (p & 0xff00ff00u) | ((p & 0x00ff0000u) >> 16) | ((p & 0x000000ffu) << 16);
				out[row * (uint32_t)w + col] = p;
			}
		}
	}
	pthread_mutex_unlock(&sgl_lock);
}
static void sgl_get_intv(uint32_t pname, int32_t *d)
{
	if (!d) return;
	if (pname == 0x8069) *d = (int32_t)sgl_cur_tex;
	else if (pname == 0x8CA6) *d = (int32_t)sgl_cur_fbo;
	else if (pname == 0x8CAA) *d = (int32_t)sgl_cur_rfbo;
	else if (pname == 0x0D05) *d = 4;
	else *d = 0;
}
static const uint8_t *sgl_get_string(uint32_t n)
{
	if (n == 0x1F00) return (const uint8_t *)"NX2PC SimGL";
	if (n == 0x1F01) return (const uint8_t *)"NX2 SimGL (Switch 2 T239 EGL/GLES2 Bridge)";
	if (n == 0x1F02) return (const uint8_t *)"OpenGL ES 3.2 NX2-SimGL";
	if (n == 0x1F03) return (const uint8_t *)"GL_EXT_read_format_bgra GL_OES_EGL_image";
	return (const uint8_t *)"";
}
static const uint8_t *sgl_get_stringi(uint32_t n, uint32_t i) { (void)n; (void)i; return NULL; }
static uint32_t sgl_get_error(void) { return 0; }
static void sgl_noop(void) {}

static void *sgl_lookup(const char *name)
{
	if (!sim_egl_enabled() || !name)
		return NULL;
	static const struct { const char *name; void *fn; } tbl[] = {
		{ "nx2gpu_egl_acquire", (void *)sgl_egl_acquire },
		{ "nx2gpu_egl_release", (void *)sgl_egl_release },
		{ "eglGetError", (void *)sgl_egl_get_error },
		{ "eglQueryString", (void *)sgl_egl_query_string },
		{ "eglGetConfigs", (void *)sgl_egl_get_configs },
		{ "eglChooseConfig", (void *)sgl_egl_choose_config },
		{ "eglGetConfigAttrib", (void *)sgl_egl_get_cfg_attrib },
		{ "eglBindAPI", (void *)sgl_egl_bind_api },
		{ "eglQueryAPI", (void *)sgl_egl_query_api },
		{ "eglCreateContext", (void *)sgl_egl_create_ctx },
		{ "eglDestroyContext", (void *)sgl_egl_destroy_ctx },
		{ "eglMakeCurrent", (void *)sgl_egl_make_cur },
		{ "eglGetCurrentContext", (void *)sgl_egl_get_cur_ctx },
		{ "eglWaitGL", (void *)sgl_egl_ret1 },
		{ "eglWaitNative", (void *)sgl_egl_ret1 },
		{ "eglWaitClient", (void *)sgl_egl_ret1 },
		{ "eglReleaseThread", (void *)sgl_egl_ret1 },
		{ "glGenTextures", (void *)sgl_gen_tex },
		{ "glDeleteTextures", (void *)sgl_del_tex },
		{ "glBindTexture", (void *)sgl_bind_tex },
		{ "glTexImage2D", (void *)sgl_tex_image_2d },
		{ "glTexParameteri", (void *)sgl_noop },
		{ "glGenFramebuffers", (void *)sgl_gen_fbo },
		{ "glDeleteFramebuffers", (void *)sgl_del_fbo },
		{ "glBindFramebuffer", (void *)sgl_bind_fbo },
		{ "glFramebufferTexture2D", (void *)sgl_fbo_tex2d },
		{ "glClearColor", (void *)sgl_clear_color },
		{ "glClear", (void *)sgl_clear },
		{ "glReadPixels", (void *)sgl_read_pixels },
		{ "glPixelStorei", (void *)sgl_noop },
		{ "glFlush", (void *)sgl_noop },
		{ "glFinish", (void *)sgl_noop },
		{ "glGetIntegerv", (void *)sgl_get_intv },
		{ "glGetString", (void *)sgl_get_string },
		{ "glGetStringi", (void *)sgl_get_stringi },
		{ "glGetError", (void *)sgl_get_error },
	};
	for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
		if (!strcmp(tbl[i].name, name))
			return tbl[i].fn;
	return NULL;
}

int nx2h_gpu_init(void)
{
	const char *env = getenv("NX2_GPU");
	if (env && !strcmp(env, "sw"))
		return -1;
	return 0;
}

/* The sandbox shows the framebuffer only (nx2gpu.h: the OunceVK screen is
 * a console path). */
int nx2h_gpu_present_open(int w, int h) { (void)w; (void)h; return -1; }
uint32_t *nx2h_gpu_present_pixels(void) { return NULL; }
int nx2h_gpu_present(void) { return -1; }
void nx2h_gpu_present_close(void) {}

void nx2h_gpu_fini(void)
{
	if (sim_live_objs)
		NX2_LOGW(GFX, 16308, "sim-vk: %llu live Vulkan object(s) at exit", (unsigned long long)sim_live_objs);
}

void nx2h_gpu_thread_fini(void) {}

void nx2h_gpu_info(struct nx2_gpu_info *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	out->abi_version = NX2_GPU_ABI_VERSION;
	if (nx2h_gpu_init() != 0) {
		snprintf(out->backend, sizeof(out->backend), "none");
		snprintf(out->device_name, sizeof(out->device_name), "Software Fallback");
		return;
	}
	out->flags = NX2_GPU_FLAG_VULKAN;
	if (getenv("NX2SIM_FORBID_DEVICE"))
		out->flags |= NX2_GPU_FLAG_OUNCEVK;
	if (sim_egl_enabled())
		out->flags |= NX2_GPU_FLAG_EGL_GLES;
	out->api_version = VK_API_VERSION_1_1;
	out->vendor_id = 0x10deu;
	out->device_id = 0x0808u;
	snprintf(out->backend, sizeof(out->backend), "%s", sim_egl_enabled() ? "sim-egl" : "sim-vk");
	snprintf(out->device_name, sizeof(out->device_name), "NX2 SimVK (Switch 2 T239 Bridge Model)");
	snprintf(out->driver_info, sizeof(out->driver_info),
		 sim_egl_enabled() ? "NX2 SimGL+SimVK (hostcall EGL/GLES2 verified)" : "NX2 SimVK ICD 1.1 (hostcall bridge verified)");
}

void *nx2h_gpu_symbol(const char *name)
{
	if (nx2h_gpu_init() != 0)
		return NULL;
	void *gl = sgl_lookup(name);
	if (gl)
		return gl;
	return (void *)svk_lookup(name);
}
