/* SPDX-License-Identifier: GPL-2.0-or-later
 * libgbm.so.1 - Lightweight KMS dumb-buffer GBM implementation for NX2Linux.
 *
 * Allocates linear XRGB8888 / ARGB8888 buffers directly on /dev/dri/card0
 * (nx2drm) via DRM_IOCTL_MODE_CREATE_DUMB / MAP_DUMB / PRIME_HANDLE_TO_FD,
 * exposing their shared-address-space vaddr to libEGL.so.1 via PRIME handle
 * lookup so KWin 6.8 composites on Switch 2's NVIDIA T239 GPU with zero Mesa
 * dri_gbm / libLLVM overhead.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>

#include "nx2_gpu_bridge.h"
#include "buffer_bounds.h"

union gbm_bo_handle {
	void *ptr;
	int32_t s32;
	uint32_t u32;
	int64_t s64;
	uint64_t u64;
};

struct gbm_format_name_desc {
	char name[5];
};

struct gbm_device {
	uint64_t magic;
	int drm_fd;
};

struct gbm_bo {
	struct gbm_device *dev;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t handle;
	uint32_t pitch;
	uint64_t size;
	void *vaddr;
	int prime_fd;
	void *user_data;
	void (*destroy_user_data)(struct gbm_bo *, void *);
	int locked;
};

struct gbm_surface {
	uint64_t magic;
	struct gbm_device *dev;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	struct gbm_bo *bos[2];
	int cur_back;
	int front_idx;
	int swapping;
};

static pthread_mutex_t bo_lock = PTHREAD_MUTEX_INITIALIZER;

__attribute__((visibility("default")))
int nx2_gbm_is_device(const void *ptr)
{
	if (!ptr)
		return 0;
	const struct gbm_device *d = (const struct gbm_device *)ptr;
	return d->magic == NX2_GBM_DEV_MAGIC;
}

__attribute__((visibility("default")))
int nx2_gbm_is_surface(const void *ptr)
{
	if (!ptr)
		return 0;
	const struct gbm_surface *s = (const struct gbm_surface *)ptr;
	return s->magic == NX2_GBM_SURF_MAGIC;
}

/* Import both local and foreign BOs on a private DRM file. KWin may
 * already have destroyed the gbm_bo after exporting its fd. A live GEM
 * handle on this file names the object uniquely, unlike an fd number,
 * (st_dev, st_ino) or a possibly aliased NOMMU mapping address. */
struct nx2_dmabuf {
	struct nx2_dmabuf *next;
	struct nx2_gbm_bo_info info;
	int pin;
	unsigned refs;
};
static struct nx2_dmabuf *maps;
static int import_fd = -1;

static int open_nx2drm(void)
{
	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -1;
	char name[16] = {0};
	struct drm_version v = { .name_len = sizeof(name) - 1, .name = name };
	if (ioctl(fd, DRM_IOCTL_VERSION, &v) || strcmp(name, "nx2drm")) {
		close(fd);
		return -1;
	}
	return fd;
}

__attribute__((visibility("default")))
struct nx2_dmabuf *nx2_gbm_map_dmabuf(int fd, struct nx2_gbm_bo_info *out)
{
	if (!out || fd < 0)
		return NULL;
	int pin = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	if (pin < 0)
		return NULL;
	struct stat st;
	if (fstat(pin, &st) || st.st_size <= 0 || (uint64_t)st.st_size > SIZE_MAX) {
		close(pin);
		return NULL;
	}

	pthread_mutex_lock(&bo_lock);
	if (import_fd < 0)
		import_fd = open_nx2drm();
	struct drm_prime_handle p = { .fd = pin };
	if (import_fd < 0 || ioctl(import_fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &p))
		goto fail;
	/* Repeated FD_TO_HANDLE returns the same non-refcounted handle. */
	for (struct nx2_dmabuf *it = maps; it; it = it->next) {
		if (it->info.handle != p.handle)
			continue;
		if (it->refs == UINT_MAX || it->info.size != (uint64_t)st.st_size)
			goto fail;
		++it->refs;
		*out = it->info;
		pthread_mutex_unlock(&bo_lock);
		close(pin);
		return it;
	}
	struct nx2_dmabuf *map = calloc(1, sizeof(*map));
	struct drm_mode_map_dumb m = { .handle = p.handle };
	if (!map || ioctl(import_fd, DRM_IOCTL_MODE_MAP_DUMB, &m))
		goto fail_handle;
	void *addr = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, import_fd, m.offset);
	if (addr == MAP_FAILED)
		goto fail_handle;
	map->info.vaddr = addr;
	map->info.size = st.st_size;
	map->info.handle = p.handle;
	map->refs = 1;
	map->pin = pin;
	map->next = maps;
	maps = map;
	*out = map->info;
	pthread_mutex_unlock(&bo_lock);
	return map;

fail_handle:
	free(map);
	struct drm_gem_close c = { .handle = p.handle };
	ioctl(import_fd, DRM_IOCTL_GEM_CLOSE, &c);
fail:
	if (!maps && import_fd >= 0) {
		close(import_fd);
		import_fd = -1;
	}
	pthread_mutex_unlock(&bo_lock);
	close(pin);
	return NULL;
}

__attribute__((visibility("default")))
void nx2_gbm_unmap_dmabuf(struct nx2_dmabuf *map)
{
	pthread_mutex_lock(&bo_lock);
	for (struct nx2_dmabuf **it = &maps; *it; it = &(*it)->next) {
		if (*it != map)
			continue;
		if (--map->refs == 0) {
			*it = map->next;
			munmap(map->info.vaddr, map->info.size);
			struct drm_gem_close c = { .handle = map->info.handle };
			ioctl(import_fd, DRM_IOCTL_GEM_CLOSE, &c);
			close(map->pin);
			free(map);
			if (!maps) {
				close(import_fd);
				import_fd = -1;
			}
		}
		break;
	}
	pthread_mutex_unlock(&bo_lock);
}

__attribute__((visibility("default")))
int nx2_gbm_surface_dims(void *surf_ptr, uint32_t *w, uint32_t *h, uint32_t *format)
{
	if (!nx2_gbm_is_surface(surf_ptr))
		return -1;
	struct gbm_surface *s = (struct gbm_surface *)surf_ptr;
	if (w) *w = s->width;
	if (h) *h = s->height;
	if (format) *format = s->format;
	return 0;
}

__attribute__((visibility("default")))
int nx2_gbm_surface_begin_swap(void *surf_ptr, struct nx2_gbm_bo_info *out)
{
	if (!nx2_gbm_is_surface(surf_ptr) || !out)
		return -1;
	struct gbm_surface *s = (struct gbm_surface *)surf_ptr;
	pthread_mutex_lock(&bo_lock);
	struct gbm_bo *bo = s->bos[s->cur_back];
	if (bo && bo->locked)
		bo = s->bos[s->cur_back ^ 1];
	if (s->swapping || !bo || bo->locked) {
		pthread_mutex_unlock(&bo_lock);
		return -1;
	}
	s->swapping = 1;
	if (bo != s->bos[s->cur_back])
		s->cur_back ^= 1;
	out->vaddr = bo->vaddr;
	out->width = bo->width;
	out->height = bo->height;
	out->pitch = bo->pitch;
	out->format = bo->format;
	out->size = bo->size;
	out->handle = bo->handle;
	pthread_mutex_unlock(&bo_lock);
	return 0;
}

__attribute__((visibility("default")))
void nx2_gbm_surface_finish_swap(void *surf_ptr, int success)
{
	if (!nx2_gbm_is_surface(surf_ptr))
		return;
	struct gbm_surface *s = (struct gbm_surface *)surf_ptr;
	pthread_mutex_lock(&bo_lock);
	if (success && s->swapping) {
		s->front_idx = s->cur_back;
		s->cur_back ^= 1;
	}
	s->swapping = 0;
	pthread_mutex_unlock(&bo_lock);
}

__attribute__((visibility("default")))
struct gbm_device *gbm_create_device(int fd)
{
	if (fd < 0)
		return NULL;
	struct gbm_device *d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->magic = NX2_GBM_DEV_MAGIC;
	d->drm_fd = fd;
	return d;
}

__attribute__((visibility("default")))
void gbm_device_destroy(struct gbm_device *gbm)
{
	if (!gbm)
		return;
	gbm->magic = 0;
	free(gbm);
}

__attribute__((visibility("default")))
int gbm_device_get_fd(struct gbm_device *gbm)
{
	return gbm ? gbm->drm_fd : -1;
}

__attribute__((visibility("default")))
const char *gbm_device_get_backend_name(struct gbm_device *gbm)
{
	(void)gbm;
	return "nx2drm";
}

static uint32_t normalize_format(uint32_t fmt)
{
	/* Legacy GBM_BO_FORMAT_* constants (0 = XRGB8888, 1 = ARGB8888) */
	if (fmt == 0)
		return DRM_FORMAT_XRGB8888;
	if (fmt == 1)
		return DRM_FORMAT_ARGB8888;
	return fmt;
}

__attribute__((visibility("default")))
int gbm_device_is_format_supported(struct gbm_device *gbm, uint32_t format, uint32_t flags)
{
	(void)gbm;
	(void)flags;
	uint32_t f = normalize_format(format);
	return f == DRM_FORMAT_XRGB8888 || f == DRM_FORMAT_ARGB8888 ||
	       f == DRM_FORMAT_XBGR8888 || f == DRM_FORMAT_ABGR8888;
}

__attribute__((visibility("default")))
int gbm_device_get_format_modifier_plane_count(struct gbm_device *gbm, uint32_t format, uint64_t modifier)
{
	if (!gbm_device_is_format_supported(gbm, format, 0))
		return -1;
	if (modifier != DRM_FORMAT_MOD_LINEAR)
		return -1;
	return 1;
}

__attribute__((visibility("default")))
struct gbm_bo *gbm_bo_create(struct gbm_device *gbm, uint32_t width, uint32_t height,
			     uint32_t format, uint32_t flags)
{
	(void)flags;
	if (!gbm || !width || !height || !gbm_device_is_format_supported(gbm, format, flags))
		return NULL;
	uint32_t fmt = normalize_format(format);
	struct drm_mode_create_dumb creq;
	memset(&creq, 0, sizeof(creq));
	creq.width = width;
	creq.height = height;
	creq.bpp = 32;
	if (ioctl(gbm->drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
		return NULL;

	struct drm_mode_map_dumb mreq;
	memset(&mreq, 0, sizeof(mreq));
	mreq.handle = creq.handle;
	if (!nx2_buffer_fits(width, height, creq.pitch, 0, creq.size) ||
	    ioctl(gbm->drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
		struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
		ioctl(gbm->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
		return NULL;
	}
	void *vaddr = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, gbm->drm_fd, mreq.offset);
	if (vaddr == MAP_FAILED) {
		struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
		ioctl(gbm->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
		return NULL;
	}

	struct drm_prime_handle preq;
	memset(&preq, 0, sizeof(preq));
	preq.handle = creq.handle;
	preq.flags = DRM_CLOEXEC | DRM_RDWR;
	preq.fd = -1;
	if (ioctl(gbm->drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &preq) < 0) {
		munmap(vaddr, creq.size);
		struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
		ioctl(gbm->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
		return NULL;
	}

	struct gbm_bo *bo = calloc(1, sizeof(*bo));
	if (!bo) {
		close(preq.fd);
		munmap(vaddr, creq.size);
		struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
		ioctl(gbm->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
		return NULL;
	}
	bo->dev = gbm;
	bo->width = width;
	bo->height = height;
	bo->format = fmt;
	bo->handle = creq.handle;
	bo->pitch = creq.pitch;
	bo->size = creq.size;
	bo->vaddr = vaddr;
	bo->prime_fd = preq.fd;
	return bo;
}

static int offers_linear(const uint64_t *modifiers, unsigned count)
{
	for (unsigned i = 0; modifiers && i < count; ++i)
		if (modifiers[i] == DRM_FORMAT_MOD_LINEAR)
			return 1;
	errno = EINVAL;
	return 0;
}

__attribute__((visibility("default")))
struct gbm_bo *gbm_bo_create_with_modifiers2(struct gbm_device *gbm, uint32_t width, uint32_t height,
					     uint32_t format, const uint64_t *modifiers,
					     unsigned int count, uint32_t flags)
{
	if (!offers_linear(modifiers, count))
		return NULL;
	return gbm_bo_create(gbm, width, height, format, flags);
}

__attribute__((visibility("default")))
struct gbm_bo *gbm_bo_create_with_modifiers(struct gbm_device *gbm, uint32_t width, uint32_t height,
					    uint32_t format, const uint64_t *modifiers,
					    unsigned int count)
{
	return gbm_bo_create_with_modifiers2(gbm, width, height, format, modifiers, count, 0);
}

__attribute__((visibility("default")))
void gbm_bo_destroy(struct gbm_bo *bo)
{
	if (!bo)
		return;
	if (bo->destroy_user_data)
		bo->destroy_user_data(bo, bo->user_data);
	if (bo->prime_fd >= 0)
		close(bo->prime_fd);
	if (bo->vaddr)
		munmap(bo->vaddr, bo->size);
	if (bo->dev && bo->handle) {
		struct drm_mode_destroy_dumb dreq = { .handle = bo->handle };
		ioctl(bo->dev->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
	free(bo);
}

__attribute__((visibility("default"))) uint32_t gbm_bo_get_width(struct gbm_bo *bo) { return bo ? bo->width : 0; }
__attribute__((visibility("default"))) uint32_t gbm_bo_get_height(struct gbm_bo *bo) { return bo ? bo->height : 0; }
__attribute__((visibility("default"))) uint32_t gbm_bo_get_stride(struct gbm_bo *bo) { return bo ? bo->pitch : 0; }
__attribute__((visibility("default"))) uint32_t gbm_bo_get_stride_for_plane(struct gbm_bo *bo, int plane) { return (bo && plane == 0) ? bo->pitch : 0; }
__attribute__((visibility("default"))) uint32_t gbm_bo_get_format(struct gbm_bo *bo) { return bo ? bo->format : 0; }
__attribute__((visibility("default"))) uint32_t gbm_bo_get_bpp(struct gbm_bo *bo) { (void)bo; return 32; }
__attribute__((visibility("default"))) uint32_t gbm_bo_get_offset(struct gbm_bo *bo, int plane) { (void)bo; (void)plane; return 0; }
__attribute__((visibility("default"))) struct gbm_device *gbm_bo_get_device(struct gbm_bo *bo) { return bo ? bo->dev : NULL; }
__attribute__((visibility("default"))) int gbm_bo_get_plane_count(struct gbm_bo *bo) { return bo ? 1 : 0; }
__attribute__((visibility("default"))) uint64_t gbm_bo_get_modifier(struct gbm_bo *bo) { (void)bo; return DRM_FORMAT_MOD_LINEAR; }

__attribute__((visibility("default")))
union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *bo)
{
	union gbm_bo_handle h = { .u64 = 0 };
	if (bo)
		h.u32 = bo->handle;
	return h;
}

__attribute__((visibility("default")))
union gbm_bo_handle gbm_bo_get_handle_for_plane(struct gbm_bo *bo, int plane)
{
	union gbm_bo_handle h = { .u64 = 0 };
	if (bo && plane == 0)
		h.u32 = bo->handle;
	return h;
}

__attribute__((visibility("default")))
int gbm_bo_get_fd(struct gbm_bo *bo)
{
	if (!bo || bo->prime_fd < 0)
		return -1;
	return fcntl(bo->prime_fd, F_DUPFD_CLOEXEC, 0);
}

__attribute__((visibility("default")))
int gbm_bo_get_fd_for_plane(struct gbm_bo *bo, int plane)
{
	if (!bo || plane != 0)
		return -1;
	return gbm_bo_get_fd(bo);
}

__attribute__((visibility("default")))
void *gbm_bo_map(struct gbm_bo *bo, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
		 uint32_t flags, uint32_t *stride, void **map_data)
{
	(void)flags;
	if (!bo || !bo->vaddr || !width || !height || x >= bo->width || y >= bo->height ||
	    width > bo->width - x || height > bo->height - y)
		return NULL;
	if (stride)
		*stride = bo->pitch;
	if (map_data)
		*map_data = bo;
	return (uint8_t *)bo->vaddr + (size_t)y * bo->pitch + (size_t)x * 4;
}

__attribute__((visibility("default")))
void gbm_bo_unmap(struct gbm_bo *bo, void *map_data)
{
	(void)bo;
	(void)map_data;
}

__attribute__((visibility("default")))
int gbm_bo_write(struct gbm_bo *bo, const void *buf, size_t count)
{
	if (!bo || !bo->vaddr || !buf || count > bo->size)
		return -1;
	memcpy(bo->vaddr, buf, count);
	return 0;
}

__attribute__((visibility("default")))
void gbm_bo_set_user_data(struct gbm_bo *bo, void *data, void (*destroy_user_data)(struct gbm_bo *, void *))
{
	if (!bo)
		return;
	bo->user_data = data;
	bo->destroy_user_data = destroy_user_data;
}

__attribute__((visibility("default")))
void *gbm_bo_get_user_data(struct gbm_bo *bo)
{
	return bo ? bo->user_data : NULL;
}

__attribute__((visibility("default")))
char *gbm_format_get_name(uint32_t gbm_format, struct gbm_format_name_desc *desc)
{
	if (!desc)
		return NULL;
	uint32_t f = normalize_format(gbm_format);
	desc->name[0] = (char)(f & 0xff);
	desc->name[1] = (char)((f >> 8) & 0xff);
	desc->name[2] = (char)((f >> 16) & 0xff);
	desc->name[3] = (char)((f >> 24) & 0xff);
	desc->name[4] = '\0';
	return desc->name;
}

__attribute__((visibility("default")))
struct gbm_bo *gbm_bo_import(struct gbm_device *gbm, uint32_t type, void *buffer, uint32_t usage)
{
	(void)gbm;
	(void)type;
	(void)buffer;
	(void)usage;
	errno = ENOSYS;
	return NULL;
}

__attribute__((visibility("default")))
struct gbm_surface *gbm_surface_create(struct gbm_device *gbm, uint32_t width, uint32_t height,
				       uint32_t format, uint32_t flags)
{
	if (!gbm || !width || !height || !gbm_device_is_format_supported(gbm, format, flags))
		return NULL;
	struct gbm_surface *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->magic = NX2_GBM_SURF_MAGIC;
	s->dev = gbm;
	s->width = width;
	s->height = height;
	s->format = normalize_format(format);
	for (int i = 0; i < 2; i++) {
		s->bos[i] = gbm_bo_create(gbm, width, height, s->format, flags);
		if (!s->bos[i]) {
			if (i == 1)
				gbm_bo_destroy(s->bos[0]);
			free(s);
			return NULL;
		}
	}
	s->cur_back = 0;
	s->front_idx = -1;
	return s;
}

__attribute__((visibility("default")))
struct gbm_surface *gbm_surface_create_with_modifiers2(struct gbm_device *gbm, uint32_t width, uint32_t height,
						       uint32_t format, const uint64_t *modifiers,
						       unsigned int count, uint32_t flags)
{
	if (!offers_linear(modifiers, count))
		return NULL;
	return gbm_surface_create(gbm, width, height, format, flags);
}

__attribute__((visibility("default")))
struct gbm_surface *gbm_surface_create_with_modifiers(struct gbm_device *gbm, uint32_t width, uint32_t height,
						      uint32_t format, const uint64_t *modifiers,
						      unsigned int count)
{
	return gbm_surface_create_with_modifiers2(gbm, width, height, format, modifiers, count, 0);
}

__attribute__((visibility("default")))
void gbm_surface_destroy(struct gbm_surface *surface)
{
	if (!surface)
		return;
	surface->magic = 0;
	for (int i = 0; i < 2; i++)
		if (surface->bos[i])
			gbm_bo_destroy(surface->bos[i]);
	free(surface);
}

__attribute__((visibility("default")))
struct gbm_bo *gbm_surface_lock_front_buffer(struct gbm_surface *surface)
{
	if (!surface)
		return NULL;
	pthread_mutex_lock(&bo_lock);
	int idx = surface->front_idx;
	struct gbm_bo *bo = idx < 0 || (surface->swapping && idx == surface->cur_back)
				? NULL : surface->bos[idx];
	if (bo && !bo->locked)
		bo->locked = 1;
	else
		bo = NULL;
	pthread_mutex_unlock(&bo_lock);
	return bo;
}

__attribute__((visibility("default")))
void gbm_surface_release_buffer(struct gbm_surface *surface, struct gbm_bo *bo)
{
	pthread_mutex_lock(&bo_lock);
	if (surface && bo && (bo == surface->bos[0] || bo == surface->bos[1]))
		bo->locked = 0;
	pthread_mutex_unlock(&bo_lock);
}

__attribute__((visibility("default")))
int gbm_surface_has_free_buffers(struct gbm_surface *surface)
{
	if (!surface)
		return 0;
	pthread_mutex_lock(&bo_lock);
	int available = !surface->swapping && (!surface->bos[0]->locked || !surface->bos[1]->locked);
	pthread_mutex_unlock(&bo_lock);
	return available;
}
