/* SPDX-License-Identifier: GPL-2.0-or-later
 * Use the real EGL attribute parser, with a stub for DRM mapping only.
 * Link with -ffunction-sections -Wl,--gc-sections on the host. */
#include "../guest/libegl_nx2.c"
#include <assert.h>

static unsigned mapped;
static uint32_t pixels[9];
static uint64_t size = sizeof(pixels);

struct nx2_dmabuf *nx2_gbm_map_dmabuf(int fd, struct nx2_gbm_bo_info *out)
{
	assert(fd == 7);
	++mapped;
	out->vaddr = pixels;
	out->size = size;
	return (void *)pixels;
}

void nx2_gbm_unmap_dmabuf(struct nx2_dmabuf *map)
{
	assert(map == (void *)pixels && mapped);
	--mapped;
}

void nx2_gl_publish_image(struct nx2_egl_image *image)
{
	assert(image->map == (void *)pixels && image->vaddr == pixels + 1);
	assert(image->pitch == 20 && image->width == 3 && image->height == 2);
}

int main(void)
{
	EGLint narrow[] = {
		EGL_WIDTH, 3, EGL_HEIGHT, 2, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_XRGB8888,
		EGL_DMA_BUF_PLANE0_FD_EXT, 7, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 4,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, 20, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,
		EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0, EGL_NONE
	};
	EGLAttrib wide[sizeof(narrow) / sizeof(*narrow)];
	for (unsigned i = 0; i < sizeof(wide) / sizeof(*wide); ++i)
		wide[i] = narrow[i];
	for (int k = 0; k < 2; k++) {
		const void *attrs = k ? (void *)narrow : (void *)wide;
		struct nx2_egl_image *image = create_dmabuf_image(attrs, k);
		assert(image && mapped == 1);
		image->release(image->map);
		free(image);
		--size;
		assert(!create_dmabuf_image(attrs, k) && !mapped);
		++size;
	}
	wide[1] += (EGLAttrib)1 << 32;
	assert(!create_dmabuf_image(wide, 0));
	for (int i = 13; i <= 15; i += 2) {
		narrow[i] = 1;
		assert(!create_dmabuf_image(narrow, 1));
		narrow[i] = 0;
	}
	/* DRM_FORMAT_MOD_INVALID, spelled out or left out (KWin, KPipeWire) */
	narrow[13] = -1;
	narrow[15] = 0x00ffffff;
	for (int end = 16; end >= 12; end -= 4) {
		narrow[end] = EGL_NONE;
		struct nx2_egl_image *image = create_dmabuf_image(narrow, 1);
		assert(image && mapped == 1);
		image->release(image->map);
		free(image);
	}
	narrow[12] = EGL_SAMPLE_RANGE_HINT_EXT;   /* a hint does not matter */
	narrow[14] = 0x9999;                      /* an unknown attribute does */
	assert(!create_dmabuf_image(narrow, 1) && !mapped);
	return 0;
}
