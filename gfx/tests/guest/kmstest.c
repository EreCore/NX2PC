/* SPDX-License-Identifier: GPL-2.0-or-later
 * kmstest - guest program (Arch Linux ARM, aarch64) that checks the path
 * KWin uses on NX2PC's KMS device: modeset with a dumb buffer, then GBM +
 * EGL (Mesa kms_swrast/softpipe) rendering into scanout buffers with page
 * flips. Prints one line per step; exit 0 if all steps worked.
 *   kmstest [/dev/dri/card0] [frames]
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#define STEP(ok, ...) do { printf("kmstest: %s ", (ok) ? "OK    " : "ERROR"); printf(__VA_ARGS__); printf("\n"); fflush(stdout); if (!(ok)) return 1; } while (0)

static void flip_done(int fd, unsigned seq, unsigned s, unsigned us, void *data) { *(int *)data = 0; }

static uint32_t fb_of(int fd, struct gbm_bo *bo)
{
	uint32_t *id = gbm_bo_get_user_data(bo);
	if (id)
		return *id;
	id = malloc(sizeof(*id));
	uint32_t h[4] = { gbm_bo_get_handle(bo).u32 }, p[4] = { gbm_bo_get_stride(bo) }, o[4] = { 0 };
	if (drmModeAddFB2(fd, gbm_bo_get_width(bo), gbm_bo_get_height(bo), GBM_FORMAT_XRGB8888, h, p, o, id, 0)) {
		free(id);
		return 0;
	}
	gbm_bo_set_user_data(bo, id, NULL);
	return *id;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/dri/card0";
	int frames = argc > 2 ? atoi(argv[2]) : 30;
	int fd = open(dev, O_RDWR | O_CLOEXEC);
	STEP(fd >= 0, "open %s (%s)", dev, fd < 0 ? strerror(errno) : "ok");
	drmVersionPtr v = drmGetVersion(fd);
	STEP(v != NULL, "driver %s %d.%d", v ? v->name : "?", v ? v->version_major : 0, v ? v->version_minor : 0);
	drmModeRes *res = drmModeGetResources(fd);
	STEP(res && res->count_connectors && res->count_crtcs, "resources: %d crtc, %d connector", res ? res->count_crtcs : 0,
	     res ? res->count_connectors : 0);
	drmModeConnector *con = drmModeGetConnector(fd, res->connectors[0]);
	STEP(con && con->connection == DRM_MODE_CONNECTED && con->count_modes, "connector %u connected, %d modes", con->connector_id,
	     con->count_modes);
	drmModeModeInfo mode = con->modes[0];
	uint32_t crtc = res->crtcs[0];
	printf("kmstest: mode %s %dx%d@%d\n", mode.name, mode.hdisplay, mode.vdisplay, mode.vrefresh);

	/* 1: dumb buffer, mapped and filled by the CPU */
	struct drm_mode_create_dumb cd = { .width = mode.hdisplay, .height = mode.vdisplay, .bpp = 32 };
	STEP(!drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd), "dumb buffer %ux%u pitch %u", cd.width, cd.height, cd.pitch);
	struct drm_mode_map_dumb md = { .handle = cd.handle };
	STEP(!drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md), "map offset %#llx", (unsigned long long)md.offset);
	uint32_t *px = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
	STEP(px != MAP_FAILED, "mmap %llu bytes at %p", (unsigned long long)cd.size, (void *)px);
	for (uint32_t y = 0; y < cd.height; y++)
		for (uint32_t x = 0; x < cd.width; x++)
			px[y * (cd.pitch / 4) + x] = (x * 255 / cd.width) << 16 | (y * 255 / cd.height) << 8 | 0x40;
	uint32_t dumb_fb;
	STEP(!drmModeAddFB(fd, cd.width, cd.height, 24, 32, cd.pitch, cd.handle, &dumb_fb), "framebuffer %u", dumb_fb);
	STEP(!drmModeSetCrtc(fd, crtc, dumb_fb, 0, 0, &con->connector_id, 1, &mode), "modeset (dumb buffer shown)");
	sleep(2);

	/* 2: GBM + EGL + GLES2 into scanout buffers, page flips */
	struct gbm_device *gbm = gbm_create_device(fd);
	STEP(gbm != NULL, "gbm device (backend %s)", gbm ? gbm_device_get_backend_name(gbm) : "-");
	struct gbm_surface *gs = gbm_surface_create(gbm, mode.hdisplay, mode.vdisplay, GBM_FORMAT_XRGB8888,
						    GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	STEP(gs != NULL, "gbm surface");
	PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = gpd ? gpd(EGL_PLATFORM_GBM_KHR, gbm, NULL) : eglGetDisplay((EGLNativeDisplayType)gbm);
	EGLint maj = 0, min = 0;
	STEP(dpy && eglInitialize(dpy, &maj, &min), "EGL %d.%d %s", maj, min, dpy ? eglQueryString(dpy, EGL_VENDOR) : "");
	eglBindAPI(EGL_OPENGL_ES_API);
	EGLint ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
	EGLConfig cfgs[64], cfg = NULL;
	EGLint n = 0;
	eglChooseConfig(dpy, ca, cfgs, 64, &n);
	for (int i = 0; i < n; i++) {
		EGLint id;
		eglGetConfigAttrib(dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &id);
		if (id == GBM_FORMAT_XRGB8888) {
			cfg = cfgs[i];
			break;
		}
	}
	STEP(cfg != NULL, "EGL config XRGB8888 (%d candidates)", n);
	EGLint cta[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, cta);
	EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
	STEP(ctx && surf && eglMakeCurrent(dpy, surf, surf, ctx), "GL %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
	struct gbm_bo *prev = NULL;
	int flips = 0;
	for (int f = 0; f < frames; f++) {
		float t = (float)f / (frames > 1 ? frames - 1 : 1);
		glClearColor(0.1f + 0.8f * t, 0.3f, 0.9f - 0.8f * t, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glEnable(GL_SCISSOR_TEST);   /* a moving white bar: every frame differs */
		glScissor((int)(t * (mode.hdisplay - 100)), mode.vdisplay / 2 - 50, 100, 100);
		glClearColor(1, 1, 1, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glDisable(GL_SCISSOR_TEST);
		eglSwapBuffers(dpy, surf);
		struct gbm_bo *bo = gbm_surface_lock_front_buffer(gs);
		uint32_t id = bo ? fb_of(fd, bo) : 0;
		if (!id) {
			STEP(0, "frame %d: no framebuffer for the gbm buffer", f);
		}
		if (f == 0) {
			STEP(!drmModeSetCrtc(fd, crtc, id, 0, 0, &con->connector_id, 1, &mode), "modeset (EGL buffer shown)");
		} else {
			int waiting = 1;
			if (drmModePageFlip(fd, crtc, id, DRM_MODE_PAGE_FLIP_EVENT, &waiting)) {
				STEP(0, "page flip %d: %s", f, strerror(errno));
			}
			drmEventContext ev = { .version = 2, .page_flip_handler = flip_done };
			while (waiting) {
				struct pollfd p = { fd, POLLIN, 0 };
				if (poll(&p, 1, 3000) <= 0) {
					STEP(0, "page flip %d: no event", f);
				}
				drmHandleEvent(fd, &ev);
			}
			flips++;
		}
		if (prev)
			gbm_surface_release_buffer(gs, prev);
		prev = bo;
	}
	STEP(flips == frames - 1, "%d frames rendered, %d page flips", frames, flips);
	sleep(1);
	return 0;
}
