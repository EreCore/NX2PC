/* SPDX-License-Identifier: GPL-2.0-or-later
 * Host test. memfd stands in for dma-buf. Only the DRM ioctls and the
 * mapping offset are simulated. File descriptors and mappings are real. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
static int drm_ioctl(int, unsigned long, void *);
static void *drm_map(void *, size_t, int, int, int, off_t);
#define ioctl drm_ioctl
#define mmap drm_map
#include "../guest/libgbm_nx2.c"
#undef ioctl
#undef mmap

static unsigned closed;
static int dma_fd;
static int drm_ioctl(int fd, unsigned long cmd, void *data)
{
	assert(fd == import_fd);
	if (cmd == DRM_IOCTL_PRIME_FD_TO_HANDLE) {
		struct drm_prime_handle *p = data;
		dma_fd = p->fd;
		/* A small test handle, independent of the fd number. */
		assert(pread(dma_fd, &p->handle, 4, 0) == 4);
	} else if (cmd == DRM_IOCTL_GEM_CLOSE) {
		closed++;
	} else {
		assert(cmd == DRM_IOCTL_MODE_MAP_DUMB);
	}
	return 0;
}

static void *drm_map(void *ptr, size_t size, int prot, int flags, int fd, off_t offset)
{
	return mmap(ptr, size, prot, flags, dma_fd, 0);
}

static int new_buffer(uint32_t handle)
{
	int fd = memfd_create("nx2-test", MFD_CLOEXEC);
	assert(fd >= 0 && !ftruncate(fd, 4096) && write(fd, &handle, 4) == 4);
	return fd;
}

static void *import_again(void *arg)
{
	struct nx2_gbm_bo_info info;
	struct nx2_dmabuf *m = arg;
	struct nx2_dmabuf *copy = nx2_gbm_map_dmabuf(m->pin, &info);
	assert(m == copy && info.vaddr == m->info.vaddr);
	nx2_gbm_unmap_dmabuf(copy);
	return NULL;
}

int main(void)
{
	struct nx2_dmabuf *live[80];
	struct nx2_gbm_bo_info info;
	import_fd = new_buffer(0);
	int first = -1;
	for (unsigned i = 0; i < 80; ++i) {
		int fd = new_buffer(i + 1);
		if (!i)
			first = fd;
		assert(fd == first);
		live[i] = nx2_gbm_map_dmabuf(fd, &info);
		assert(live[i] && info.handle == i + 1 && info.size == 4096);
		close(fd);
	}
	pthread_t threads[4];
	for (unsigned i = 0; i < 4; ++i)
		assert(!pthread_create(&threads[i], NULL, import_again, live[0]));
	for (unsigned i = 0; i < 4; ++i)
		assert(!pthread_join(threads[i], NULL));
	assert(!closed);
	live[0]->refs = UINT_MAX;
	assert(!nx2_gbm_map_dmabuf(live[0]->pin, &info));
	live[0]->refs = 1;
	for (unsigned i = 0; i < 80; ++i) {
		assert(*(uint32_t *)live[i]->info.vaddr == i + 1);
		nx2_gbm_unmap_dmabuf(live[i]);
	}
	assert(closed == 80 && !maps && import_fd == -1);
	const uint64_t mods[] = {DRM_FORMAT_MOD_INVALID, 1, DRM_FORMAT_MOD_LINEAR};
	assert(!offers_linear(mods, 2) && offers_linear(mods, 3));
	struct gbm_bo bo[2] = {0};
	struct gbm_surface s = { .magic = NX2_GBM_SURF_MAGIC, .bos = {bo, bo + 1}, .front_idx = -1 };
	assert(!nx2_gbm_surface_begin_swap(&s, &info));
	assert(nx2_gbm_surface_begin_swap(&s, &info) == -1);
	nx2_gbm_surface_finish_swap(&s, 0);
	assert(!gbm_surface_lock_front_buffer(&s));
	assert(!nx2_gbm_surface_begin_swap(&s, &info));
	nx2_gbm_surface_finish_swap(&s, 1);
	assert(gbm_surface_lock_front_buffer(&s) == bo);
	assert(!nx2_gbm_surface_begin_swap(&s, &info));
	nx2_gbm_surface_finish_swap(&s, 1);
	assert(gbm_surface_lock_front_buffer(&s) == bo + 1);
	assert(nx2_gbm_surface_begin_swap(&s, &info) == -1);
	return 0;
}
