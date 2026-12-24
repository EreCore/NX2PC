/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2-gfx-probe - fast GPU bridge info & EGL/GBM backend health probe.
 *
 * Usage:
 *   nx2-gfx-probe --info   (instant syscall NX2_SYS_GPU_INFO, no dlopen)
 *   nx2-gfx-probe --egl    (probes GBM/EGL/GLES2 context with current Mesa env)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NX2_SYS_GPU_INFO 0x4e5810L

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

/* Minimal EGL / GLES2 / GBM ABI constants */
#define EGL_NO_DISPLAY ((void *)0)
#define EGL_NO_CONTEXT ((void *)0)
#define EGL_NO_SURFACE ((void *)0)
#define EGL_NONE 0x3038
#define EGL_SURFACE_TYPE 0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_WINDOW_BIT 0x0004
#define EGL_PBUFFER_BIT 0x0001
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_PLATFORM_GBM_KHR 0x31D7
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define DRM_FORMAT_ARGB8888 0x34325241u
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_TEXTURE_2D 0x0DE1
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_COLOR_BUFFER_BIT 0x4000

static int do_info(void)
{
	struct nx2_gpu_info gi;
	memset(&gi, 0, sizeof(gi));
	if (syscall(NX2_SYS_GPU_INFO, &gi) != 0) {
		printf("backend=none\nhw_accel=0\nvulkan_icd=0\negl_gles=0\ndevice=Software Fallback\n");
		return 0;
	}
	printf("backend=%s\nhw_accel=%s\nvulkan_icd=%u\negl_gles=%u\ndevice=%s\ndriver=%s\n",
	       gi.backend[0] ? gi.backend : "none",
	       (gi.flags & 4u) ? "unverified" : "0",
	       (gi.flags & 2u) ? 1u : 0u,
	       (gi.flags & 4u) ? 1u : 0u,
	       gi.device_name,
	       gi.driver_info);
	return 0;
}

static int do_egl(void)
{
	void *egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
	void *gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
	if (!egl || !gles) {
		fprintf(stderr, "nx2-gfx-probe: dlopen failed (%s)\n", dlerror());
		return 1;
	}
	void *(*p_get_proc)(const char *) = dlsym(egl, "eglGetProcAddress");
	void *(*p_get_disp)(void *) = dlsym(egl, "eglGetDisplay");
	unsigned (*p_init)(void *, int *, int *) = dlsym(egl, "eglInitialize");
	unsigned (*p_term)(void *) = dlsym(egl, "eglTerminate");
	unsigned (*p_bind)(unsigned) = dlsym(egl, "eglBindAPI");
	unsigned (*p_choose)(void *, const int *, void **, int, int *) = dlsym(egl, "eglChooseConfig");
	void *(*p_create_ctx)(void *, void *, void *, const int *) = dlsym(egl, "eglCreateContext");
	unsigned (*p_destroy_ctx)(void *, void *) = dlsym(egl, "eglDestroyContext");
	unsigned (*p_make_cur)(void *, void *, void *, void *) = dlsym(egl, "eglMakeCurrent");
	const unsigned char *(*p_gl_str)(unsigned) = dlsym(gles, "glGetString");
	void (*p_gl_finish)(void) = dlsym(gles, "glFinish");
	if (!p_init || !p_term || !p_bind || !p_choose || !p_create_ctx || !p_make_cur || !p_gl_str) {
		fprintf(stderr, "nx2-gfx-probe: missing EGL/GLES2 entrypoints\n");
		return 2;
	}

	void *(*p_get_plat)(unsigned, void *, const int *) = NULL;
	if (p_get_proc)
		p_get_plat = (void *(*)(unsigned, void *, const int *))p_get_proc("eglGetPlatformDisplayEXT");

	int drm_fd = -1;
	void *gbm_lib = NULL;
	void *gbm_dev = NULL;
	void (*p_gbm_destroy)(void *) = NULL;
	void *dpy = EGL_NO_DISPLAY;

	const char *card = getenv("KWIN_DRM_DEVICES");
	if (!card || !*card)
		card = "/dev/dri/card0";
	drm_fd = open(card, O_RDWR | O_CLOEXEC);
	if (drm_fd >= 0) {
		gbm_lib = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
		if (gbm_lib) {
			void *(*p_gbm_create)(int) = dlsym(gbm_lib, "gbm_create_device");
			p_gbm_destroy = dlsym(gbm_lib, "gbm_device_destroy");
			if (p_gbm_create)
				gbm_dev = p_gbm_create(drm_fd);
		}
	}
	if (gbm_dev && p_get_plat)
		dpy = p_get_plat(EGL_PLATFORM_GBM_KHR, gbm_dev, NULL);
	if (dpy == EGL_NO_DISPLAY && gbm_dev && p_get_disp)
		dpy = p_get_disp(gbm_dev);
	if (dpy == EGL_NO_DISPLAY && p_get_plat)
		dpy = p_get_plat(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
	if (dpy == EGL_NO_DISPLAY) {
		fprintf(stderr, "nx2-gfx-probe: no EGL display\n");
		goto fail;
	}

	int maj = 0, min = 0;
	if (!p_init(dpy, &maj, &min)) {
		fprintf(stderr, "nx2-gfx-probe: eglInitialize failed\n");
		goto fail;
	}
	p_bind(EGL_OPENGL_ES_API);

	const int cfg_attrs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_NONE
	};
	void *cfg = NULL;
	int ncfg = 0;
	if (!p_choose(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
		fprintf(stderr, "nx2-gfx-probe: eglChooseConfig failed\n");
		p_term(dpy);
		goto fail;
	}

	const int ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	void *ctx = p_create_ctx(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
	if (ctx == EGL_NO_CONTEXT) {
		fprintf(stderr, "nx2-gfx-probe: eglCreateContext failed\n");
		p_term(dpy);
		goto fail;
	}

	if (!p_make_cur(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		fprintf(stderr, "nx2-gfx-probe: eglMakeCurrent(surfaceless) failed\n");
		if (p_destroy_ctx)
			p_destroy_ctx(dpy, ctx);
		p_term(dpy);
		goto fail;
	}

	const char *rend = (const char *)p_gl_str(GL_RENDERER);
	const char *vend = (const char *)p_gl_str(GL_VENDOR);
	const char *ver = (const char *)p_gl_str(GL_VERSION);
	int pixel_ok = -1;
	/* End-to-end GBM -> EGLImage DMA-BUF -> FBO -> glClear -> scanout readback verify */
	if (gbm_dev && gbm_lib && p_get_proc) {
		void *(*p_bo_create)(void *, uint32_t, uint32_t, uint32_t, uint32_t) = dlsym(gbm_lib, "gbm_bo_create");
		void (*p_bo_destroy)(void *) = dlsym(gbm_lib, "gbm_bo_destroy");
		int (*p_bo_fd)(void *, int) = dlsym(gbm_lib, "gbm_bo_get_fd_for_plane");
		uint32_t (*p_bo_stride)(void *, int) = dlsym(gbm_lib, "gbm_bo_get_stride_for_plane");
		void *(*p_bo_map)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *, void **) = dlsym(gbm_lib, "gbm_bo_map");
		void (*p_bo_unmap)(void *, void *) = dlsym(gbm_lib, "gbm_bo_unmap");
		void *(*p_create_img)(void *, void *, unsigned, void *, const int *) = p_get_proc("eglCreateImageKHR");
		unsigned (*p_destroy_img)(void *, void *) = p_get_proc("eglDestroyImageKHR");
		void (*p_img_tex)(unsigned, void *) = p_get_proc("glEGLImageTargetTexture2DOES");
		void (*p_gen_fb)(int, unsigned *) = p_get_proc("glGenFramebuffers");
		void (*p_bind_fb)(unsigned, unsigned) = p_get_proc("glBindFramebuffer");
		void (*p_del_fb)(int, const unsigned *) = p_get_proc("glDeleteFramebuffers");
		void (*p_gen_tex)(int, unsigned *) = p_get_proc("glGenTextures");
		void (*p_bind_tex)(unsigned, unsigned) = p_get_proc("glBindTexture");
		void (*p_del_tex)(int, const unsigned *) = p_get_proc("glDeleteTextures");
		void (*p_fb_tex)(unsigned, unsigned, unsigned, unsigned, int) = p_get_proc("glFramebufferTexture2D");
		void (*p_clear_col)(float, float, float, float) = p_get_proc("glClearColor");
		void (*p_clear)(unsigned) = p_get_proc("glClear");
		if (p_bo_create && p_bo_destroy && p_bo_fd && p_bo_stride && p_bo_map && p_bo_unmap &&
		    p_create_img && p_destroy_img && p_img_tex && p_gen_fb && p_bind_fb && p_del_fb &&
		    p_gen_tex && p_bind_tex && p_del_tex && p_fb_tex && p_clear_col && p_clear) {
			void *bo = p_bo_create(gbm_dev, 64, 64, DRM_FORMAT_ARGB8888, 1);
			if (bo) {
				int bfd = p_bo_fd(bo, 0);
				uint32_t pitch = p_bo_stride(bo, 0);
				int iattrs[] = {
					EGL_WIDTH, 64, EGL_HEIGHT, 64,
					EGL_LINUX_DRM_FOURCC_EXT, (int)DRM_FORMAT_ARGB8888,
					EGL_DMA_BUF_PLANE0_FD_EXT, bfd,
					EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
					EGL_DMA_BUF_PLANE0_PITCH_EXT, (int)pitch,
					EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,
					EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
					EGL_NONE
				};
				void *img = p_create_img(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, iattrs);
				if (bfd >= 0) close(bfd);
				if (img) {
					unsigned tex = 0, fbo = 0;
					p_gen_tex(1, &tex);
					p_bind_tex(GL_TEXTURE_2D, tex);
					p_img_tex(GL_TEXTURE_2D, img);
					p_gen_fb(1, &fbo);
					p_bind_fb(GL_FRAMEBUFFER, fbo);
					p_fb_tex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
					p_clear_col(0.25f, 0.50f, 0.75f, 1.0f);
					p_clear(GL_COLOR_BUFFER_BIT);
					if (p_gl_finish)
						p_gl_finish();
					uint32_t ms = 0;
					void *md = NULL;
					uint32_t *px = p_bo_map(bo, 0, 0, 64, 64, 1, &ms, &md);
					if (px) {
						uint32_t v = px[0];
						/* ARGB8888 little-endian: B=v&0xff, G=(v>>8)&0xff, R=(v>>16)&0xff */
						int b = (int)(v & 0xff), g = (int)((v >> 8) & 0xff), r = (int)((v >> 16) & 0xff);
						pixel_ok = (r >= 58 && r <= 70 && g >= 122 && g <= 134 && b >= 185 && b <= 198) ? 1 : 0;
						if (!pixel_ok)
							fprintf(stderr, "nx2-gfx-probe: dmabuf pixel mismatch got=%#010x (r=%d g=%d b=%d)\n", v, r, g, b);
						p_bo_unmap(bo, md);
					}
					p_bind_fb(GL_FRAMEBUFFER, 0);
					p_del_fb(1, &fbo);
					p_del_tex(1, &tex);
					p_destroy_img(dpy, img);
				}
				p_bo_destroy(bo);
			}
		}
	}
	if (p_gl_finish)
		p_gl_finish();
	if (pixel_ok != 1) {
		if (pixel_ok < 0)
			fprintf(stderr, "nx2-gfx-probe: GBM readback unavailable\n");
		p_make_cur(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		if (p_destroy_ctx)
			p_destroy_ctx(dpy, ctx);
		p_term(dpy);
		goto fail;
	}
	printf("OK egl=%d.%d dmabuf_px=%d renderer=%s | vendor=%s | version=%s\n",
	       maj, min, pixel_ok, rend ? rend : "?", vend ? vend : "?", ver ? ver : "?");

	p_make_cur(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (p_destroy_ctx)
		p_destroy_ctx(dpy, ctx);
	p_term(dpy);
	if (gbm_dev && p_gbm_destroy)
		p_gbm_destroy(gbm_dev);
	if (drm_fd >= 0)
		close(drm_fd);
	return 0;

fail:
	if (gbm_dev && p_gbm_destroy)
		p_gbm_destroy(gbm_dev);
	if (drm_fd >= 0)
		close(drm_fd);
	return 3;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "--egl"))
		return do_egl();
	return do_info();
}
