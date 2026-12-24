/* SPDX-License-Identifier: GPL-2.0-or-later
 * libEGL.so.1 - Guest EGL 1.5 bridge to Switch 2's native OunceVK-GL (T239).
 *
 * Supports:
 *   - EGL_PLATFORM_GBM_KHR        (KWin 6.8 --drm on /dev/dri/card0 nx2drm)
 *   - EGL_PLATFORM_WAYLAND_KHR    (Qt6/QML: Plasma, System Settings, Firefox)
 *   - EGL_PLATFORM_SURFACELESS_MESA (nx2-gfx-probe, headless GPU rendering)
 *   - EGL_EXT_image_dma_buf_import + modifiers (KWin scanout FBOs)
 *   - EGL_EXT_device_query (reports /dev/dri/card0 hardware GPU)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-egl-backend.h>

#include "nx2_gpu_bridge.h"
#include "buffer_bounds.h"

/* Standard EGL 1.5 types & constants */
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef int32_t EGLint;
typedef intptr_t EGLAttrib;
typedef uint64_t EGLTime;
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLSurface;
typedef void *EGLContext;
typedef void *EGLClientBuffer;
typedef void *EGLImage;
typedef void *EGLSync;
typedef void *EGLDeviceEXT;
typedef void (*__eglMustCastToProperFunctionPointerType)(void);

#define EGL_FALSE 0
#define EGL_TRUE  1
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NO_IMAGE   ((EGLImage)0)
#define EGL_NO_SYNC    ((EGLSync)0)
#define EGL_NO_CONFIG_KHR ((EGLConfig)0)
#define EGL_DEFAULT_DISPLAY ((void *)0)
#define EGL_SUCCESS 0x3000
#define EGL_NOT_INITIALIZED 0x3001
#define EGL_BAD_ACCESS 0x3002
#define EGL_BAD_ALLOC 0x3003
#define EGL_BAD_ATTRIBUTE 0x3004
#define EGL_BAD_CONFIG 0x3005
#define EGL_BAD_CONTEXT 0x3006
#define EGL_BAD_DISPLAY 0x3008
#define EGL_BAD_MATCH 0x3009
#define EGL_BAD_PARAMETER 0x300C
#define EGL_BAD_SURFACE 0x300D
#define EGL_NONE 0x3038
#define EGL_DONT_CARE ((EGLint)-1)

#define EGL_ALPHA_SIZE 0x3021
#define EGL_PRESENT_OPAQUE_EXT 0x31DF
#define EGL_BLUE_SIZE 0x3022
#define EGL_GREEN_SIZE 0x3023
#define EGL_RED_SIZE 0x3024
#define EGL_DEPTH_SIZE 0x3025
#define EGL_STENCIL_SIZE 0x3026
#define EGL_NATIVE_VISUAL_ID 0x302E
#define EGL_SURFACE_TYPE 0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_PBUFFER_BIT 0x0001
#define EGL_WINDOW_BIT  0x0004
#define EGL_OPENGL_ES_BIT  0x0001
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_OPENGL_BIT     0x0008
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_OPENGL_ES_API  0x30A0
#define EGL_OPENGL_API     0x30A2

#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_EXTENSIONS 0x3055
#define EGL_CLIENT_APIS 0x308D
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_RENDER_BUFFER 0x3086
#define EGL_BACK_BUFFER 0x3084
#define EGL_BUFFER_AGE_EXT 0x313D

#define EGL_PLATFORM_GBM_KHR 0x31D7
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#define EGL_YUV_COLOR_SPACE_HINT_EXT 0x327B
#define EGL_SAMPLE_RANGE_HINT_EXT 0x327C
#define EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT 0x327D
#define EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT 0x327E

#define EGL_DEVICE_EXT 0x322C
#define EGL_DRM_DEVICE_FILE_EXT 0x3233
#define EGL_SYNC_FENCE 0x30F9
#define EGL_CONDITION_SATISFIED 0x30F6
#define EGL_SYNC_STATUS 0x30F1
#define EGL_SIGNALED 0x30F2
#define EGL_SYNC_TYPE 0x30F7

#define DRM_FORMAT_XRGB8888 0x34325258u
#define DRM_FORMAT_ARGB8888 0x34325241u
#define DRM_FORMAT_XBGR8888 0x34324258u
#define DRM_FORMAT_ABGR8888 0x34324241u
#define DRM_FORMAT_MOD_LINEAR 0ULL
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL

/* Host EGL function pointers (all wrapped via nx2_gl_wrap_host_fn) */
static pthread_mutex_t egl_lock = PTHREAD_MUTEX_INITIALIZER;
static int host_syms_ready;
static void *(*h_egl_acquire)(int *, int *);
static void (*h_egl_release)(void);
static EGLint (*h_eglGetError)(void);
static const char *(*h_eglQueryString)(EGLDisplay, EGLint);
static EGLBoolean (*h_eglGetConfigs)(EGLDisplay, EGLConfig *, EGLint, EGLint *);
static EGLBoolean (*h_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
static EGLBoolean (*h_eglGetConfigAttrib)(EGLDisplay, EGLConfig, EGLint, EGLint *);
static EGLBoolean (*h_eglBindAPI)(EGLenum);
static EGLenum (*h_eglQueryAPI)(void);
static EGLContext (*h_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
static EGLBoolean (*h_eglDestroyContext)(EGLDisplay, EGLContext);
static EGLBoolean (*h_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
static EGLSurface (*h_eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
static EGLBoolean (*h_eglDestroySurface)(EGLDisplay, EGLSurface);
static EGLContext (*h_eglGetCurrentContext)(void);
static EGLBoolean (*h_eglQueryContext)(EGLDisplay, EGLContext, EGLint, EGLint *);
static EGLBoolean (*h_eglWaitGL)(void);
static EGLBoolean (*h_eglWaitNative)(EGLint);
static EGLBoolean (*h_eglWaitClient)(void);
static EGLBoolean (*h_eglReleaseThread)(void);
static EGLSync (*h_eglCreateSync)(EGLDisplay, EGLenum, const EGLAttrib *);
static EGLBoolean (*h_eglDestroySync)(EGLDisplay, EGLSync);
static EGLint (*h_eglClientWaitSync)(EGLDisplay, EGLSync, EGLint, EGLTime);
static EGLBoolean (*h_eglWaitSync)(EGLDisplay, EGLSync, EGLint);
static EGLBoolean (*h_eglGetSyncAttrib)(EGLDisplay, EGLSync, EGLint, EGLAttrib *);

static int ensure_host_syms(void)
{
	pthread_mutex_lock(&egl_lock);
	if (host_syms_ready) {
		int ok = (h_egl_acquire != NULL);
		pthread_mutex_unlock(&egl_lock);
		return ok ? 0 : -1;
	}
	host_syms_ready = 1;
	if (nx2_gl_bridge_init() != 0) {
		pthread_mutex_unlock(&egl_lock);
		return -1;
	}
#define LOAD(var, name) do { void *_hf = nx2_gl_host_sym(name); var = _hf ? nx2_gl_wrap_host_fn(_hf) : NULL; } while (0)
	LOAD(h_egl_acquire, "nx2gpu_egl_acquire");
	LOAD(h_egl_release, "nx2gpu_egl_release");
	LOAD(h_eglGetError, "eglGetError");
	LOAD(h_eglQueryString, "eglQueryString");
	LOAD(h_eglGetConfigs, "eglGetConfigs");
	LOAD(h_eglChooseConfig, "eglChooseConfig");
	LOAD(h_eglGetConfigAttrib, "eglGetConfigAttrib");
	LOAD(h_eglBindAPI, "eglBindAPI");
	LOAD(h_eglQueryAPI, "eglQueryAPI");
	LOAD(h_eglCreateContext, "eglCreateContext");
	LOAD(h_eglDestroyContext, "eglDestroyContext");
	LOAD(h_eglMakeCurrent, "eglMakeCurrent");
	LOAD(h_eglCreatePbufferSurface, "eglCreatePbufferSurface");
	LOAD(h_eglDestroySurface, "eglDestroySurface");
	LOAD(h_eglGetCurrentContext, "eglGetCurrentContext");
	LOAD(h_eglQueryContext, "eglQueryContext");
	LOAD(h_eglWaitGL, "eglWaitGL");
	LOAD(h_eglWaitNative, "eglWaitNative");
	LOAD(h_eglWaitClient, "eglWaitClient");
	LOAD(h_eglReleaseThread, "eglReleaseThread");
	LOAD(h_eglCreateSync, "eglCreateSync");
	LOAD(h_eglDestroySync, "eglDestroySync");
	LOAD(h_eglClientWaitSync, "eglClientWaitSync");
	LOAD(h_eglWaitSync, "eglWaitSync");
	LOAD(h_eglGetSyncAttrib, "eglGetSyncAttrib");
#undef LOAD
	int ok = (h_egl_acquire != NULL && h_eglChooseConfig != NULL && h_eglCreateContext != NULL && h_eglMakeCurrent != NULL);
	pthread_mutex_unlock(&egl_lock);
	return ok ? 0 : -1;
}

/* ---- Dynamic Wayland client bindings (only loaded when Wayland platform is used) ---- */
struct wl_fns {
	int loaded;
	struct wl_event_queue *(*display_create_queue)(struct wl_display *);
	void (*event_queue_destroy)(struct wl_event_queue *);
	int (*display_roundtrip_queue)(struct wl_display *, struct wl_event_queue *);
	int (*display_dispatch_queue_pending)(struct wl_display *, struct wl_event_queue *);
	int (*display_flush)(struct wl_display *);
	void *(*proxy_create_wrapper)(void *);
	void (*proxy_wrapper_destroy)(void *);
	void (*proxy_set_queue)(struct wl_proxy *, struct wl_event_queue *);
	void (*proxy_destroy)(struct wl_proxy *);
	int (*proxy_add_listener)(struct wl_proxy *, void (**)(void), void *);
	struct wl_proxy *(*proxy_marshal_flags)(struct wl_proxy *, uint32_t, const struct wl_interface *,
						uint32_t, uint32_t, ...);
	const struct wl_interface *registry_iface;
	const struct wl_interface *shm_iface;
	const struct wl_interface *shm_pool_iface;
	const struct wl_interface *buffer_iface;
};
static struct wl_fns W;

static int load_wl_fns(void)
{
	if (W.loaded)
		return W.display_create_queue != NULL ? 0 : -1;
	W.loaded = 1;
	void *h = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_NOLOAD);
	if (!h)
		h = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
	if (!h)
		return -1;
	W.display_create_queue = dlsym(h, "wl_display_create_queue");
	W.event_queue_destroy = dlsym(h, "wl_event_queue_destroy");
	W.display_roundtrip_queue = dlsym(h, "wl_display_roundtrip_queue");
	W.display_dispatch_queue_pending = dlsym(h, "wl_display_dispatch_queue_pending");
	W.display_flush = dlsym(h, "wl_display_flush");
	W.proxy_create_wrapper = dlsym(h, "wl_proxy_create_wrapper");
	W.proxy_wrapper_destroy = dlsym(h, "wl_proxy_wrapper_destroy");
	W.proxy_set_queue = dlsym(h, "wl_proxy_set_queue");
	W.proxy_destroy = dlsym(h, "wl_proxy_destroy");
	W.proxy_add_listener = dlsym(h, "wl_proxy_add_listener");
	W.proxy_marshal_flags = dlsym(h, "wl_proxy_marshal_flags");
	W.registry_iface = dlsym(h, "wl_registry_interface");
	W.shm_iface = dlsym(h, "wl_shm_interface");
	W.shm_pool_iface = dlsym(h, "wl_shm_pool_interface");
	W.buffer_iface = dlsym(h, "wl_buffer_interface");
	return (W.display_create_queue && W.proxy_create_wrapper && W.proxy_marshal_flags &&
		W.registry_iface && W.shm_iface && W.shm_pool_iface && W.buffer_iface) ? 0 : -1;
}

/* ---- Guest EGL Display / Surface / Context structures ---- */
enum { PLAT_SURFACELESS = 0, PLAT_GBM = 1, PLAT_WAYLAND = 2 };

struct nx2_egl_display {
	uint32_t magic;
	int platform;
	void *native_dpy;
	EGLDisplay host_dpy;
	EGLConfig default_cfg;
	EGLSurface dummy_pbuf;
	int inited;
	int maj, min;
	/* Wayland private wl_shm binding */
	struct wl_event_queue *wl_queue;
	struct wl_display *wl_wrap;
	struct wl_proxy *wl_reg;
	struct wl_proxy *wl_shm;
};
#define DPY_MAGIC 0x4e584450u

static pthread_once_t tls_key_once = PTHREAD_ONCE_INIT;
static pthread_key_t tls_cleanup_key;
static int tls_cleanup_ready;

struct nx2_egl_surface;
static void set_current_surfaces(struct nx2_egl_display *dpy, struct nx2_egl_surface *draw,
				 struct nx2_egl_surface *read);

static void egl_thread_exit_cleanup(void *arg)
{
	(void)arg;
	nx2_gl_sync_dmabufs();
	set_current_surfaces(NULL, NULL, NULL);
	nx2_gl_current_context(NULL);
	if (h_eglReleaseThread)
		h_eglReleaseThread();
}

/* Mesa keeps the current context in host thread-local storage. The runtime
 * parks waiting guest threads and resumes them on another host thread unless
 * they are pinned, which the GPU system calls do (rt/sys/dispatch.c). A
 * render thread that resolved no function itself must not migrate either. */
static void pin_thread(void)
{
	static __thread int pinned;
	if (pinned)
		return;
	struct nx2_gpu_info info;
	if (!syscall(NX2_SYS_GPU_INFO, &info))
		pinned = 1;
}

static void egl_init_tls_key(void)
{
	if (pthread_key_create(&tls_cleanup_key, egl_thread_exit_cleanup) == 0)
		tls_cleanup_ready = 1;
}

struct wl_shm_slot {
	struct wl_proxy *wl_buf;
	void *data;
	size_t size;
	uint32_t w, h, stride;
	int busy;
};

enum { SURF_PBUFFER = 1, SURF_GBM = 2, SURF_WAYLAND = 3 };

struct nx2_egl_surface {
	uint32_t magic;
	int kind;
	struct nx2_egl_display *dpy;
	struct nx2_gl_frame frame;   /* see surface_begin_frame */
	uint32_t width, height;      /* of the FBO: the picture's size */
	uint32_t fbo, color_tex, ds_rb;
	int fbo_ready;
	struct nx2_gl_owner owner;   /* framebuffer names belong to one context */
	int users, destroyed;        /* current in so many contexts (egl_lock) */
	void *gbm_surf;
	struct wl_egl_window *wl_win;
	struct wl_shm_slot slots[3];
	int next_slot;
	int opaque;                  /* nothing shines through, whatever alpha is drawn */
};
#define SURF_MAGIC 0x4e585346u

static struct nx2_egl_display dpy_pool[16];
static __thread EGLint tls_egl_err = EGL_SUCCESS;
static __thread struct nx2_egl_display *tls_cur_dpy;
static __thread struct nx2_egl_surface *tls_cur_draw;
static __thread struct nx2_egl_surface *tls_cur_read;
static int dummy_device_obj = 0x54323339; /* "T239" */

static void set_err(EGLint e) { tls_egl_err = e; }

static struct nx2_egl_display *check_dpy(EGLDisplay d)
{
	struct nx2_egl_display *nd = (struct nx2_egl_display *)d;
	if (!nd || nd->magic != DPY_MAGIC) {
		set_err(EGL_BAD_DISPLAY);
		return NULL;
	}
	return nd;
}

/* ---- Wayland wl_shm helper on private event queue ---- */
static void wl_reg_global(void *data, struct wl_proxy *reg, uint32_t name, const char *iface, uint32_t ver)
{
	struct nx2_egl_display *d = data;
	if (!d->wl_shm && iface && !strcmp(iface, "wl_shm")) {
		uint32_t v = ver < 1 ? ver : 1;
		d->wl_shm = W.proxy_marshal_flags(reg, 0 /* WL_REGISTRY_BIND */, W.shm_iface, v, 0,
						  name, iface, v, NULL);
	}
}
static void wl_reg_remove(void *data, struct wl_proxy *reg, uint32_t name) { (void)data; (void)reg; (void)name; }
static void (*const wl_reg_listener[2])(void) = { (void (*)(void))wl_reg_global, (void (*)(void))wl_reg_remove };

static void wl_buf_release(void *data, struct wl_proxy *buf)
{
	(void)buf;
	struct wl_shm_slot *s = data;
	s->busy = 0;
}
static void (*const wl_buf_listener[1])(void) = { (void (*)(void))wl_buf_release };

static int wl_bind_shm(struct nx2_egl_display *d)
{
	if (d->wl_shm)
		return 0;
	if (load_wl_fns() != 0 || !d->native_dpy)
		return -1;
	struct wl_display *wd = (struct wl_display *)d->native_dpy;
	d->wl_queue = W.display_create_queue(wd);
	if (!d->wl_queue)
		return -1;
	d->wl_wrap = W.proxy_create_wrapper(wd);
	if (!d->wl_wrap)
		return -1;
	W.proxy_set_queue((struct wl_proxy *)d->wl_wrap, d->wl_queue);
	d->wl_reg = W.proxy_marshal_flags((struct wl_proxy *)d->wl_wrap, 1 /* WL_DISPLAY_GET_REGISTRY */,
					  W.registry_iface, 1, 0, NULL);
	if (!d->wl_reg)
		return -1;
	W.proxy_add_listener(d->wl_reg, (void (**)(void))wl_reg_listener, d);
	W.display_roundtrip_queue(wd, d->wl_queue);
	return d->wl_shm ? 0 : -1;
}

static void wl_slot_free(struct wl_shm_slot *s)
{
	if (s->wl_buf && W.proxy_marshal_flags) {
		W.proxy_marshal_flags(s->wl_buf, 0 /* WL_BUFFER_DESTROY */, NULL, 1, 1 /* WL_MARSHAL_FLAG_DESTROY */);
		s->wl_buf = NULL;
	}
	if (s->data && s->size) {
		munmap(s->data, s->size);
		s->data = NULL;
		s->size = 0;
	}
	s->w = s->h = s->stride = 0;
	s->busy = 0;
}

static int wl_slot_ensure(struct nx2_egl_display *d, struct wl_shm_slot *s, uint32_t w, uint32_t h, int opaque)
{
	if (s->busy || !w || !h || (uint64_t)w * h > INT32_MAX / 4)
		return -1;
	if (s->wl_buf && s->w == w && s->h == h)
		return 0;
	wl_slot_free(s);
	if (wl_bind_shm(d) != 0)
		return -1;
	uint32_t stride = w * 4;
	size_t size = (size_t)stride * h;
	int fd = (int)syscall(SYS_memfd_create, "nx2-egl-wl", 1u /* MFD_CLOEXEC */);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)size) != 0) {
		close(fd);
		return -1;
	}
	void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED) {
		close(fd);
		return -1;
	}
	struct wl_proxy *pool = W.proxy_marshal_flags(d->wl_shm, 0 /* WL_SHM_CREATE_POOL */,
						      W.shm_pool_iface, 1, 0, NULL, fd, (int32_t)size);
	close(fd);
	if (!pool) {
		munmap(mem, size);
		return -1;
	}
	struct wl_proxy *buf = W.proxy_marshal_flags(pool, 0 /* WL_SHM_POOL_CREATE_BUFFER */,
						     W.buffer_iface, 1, 0, NULL, 0,
						     (int32_t)w, (int32_t)h, (int32_t)stride,
						     opaque ? 1 /* WL_SHM_FORMAT_XRGB8888 */ : 0 /* ARGB8888 */);
	W.proxy_marshal_flags(pool, 1 /* WL_SHM_POOL_DESTROY */, NULL, 1, 1 /* WL_MARSHAL_FLAG_DESTROY */);
	if (!buf) {
		munmap(mem, size);
		return -1;
	}
	W.proxy_set_queue(buf, d->wl_queue);
	if (W.proxy_add_listener(buf, (void (**)(void))wl_buf_listener, s) < 0) {
		W.proxy_marshal_flags(buf, 0, NULL, 1, 1);
		munmap(mem, size);
		return -1;
	}
	s->wl_buf = buf;
	s->data = mem;
	s->size = size;
	s->w = w;
	s->h = h;
	s->stride = stride;
	s->busy = 0;
	return 0;
}

/* Makes the FBO of the current context fit the window. Only between two
 * frames: new storage has no picture. A resize during a frame (Qt's main
 * thread while the render thread draws a tooltip or menu) waits until that
 * frame is out, as in Mesa. Before, eglSwapBuffers resized first and then
 * presented the new, undefined storage - the noise in the taskbar previews
 * (hardware session 49). */
static int surface_ensure_fbo(struct nx2_egl_surface *s)
{
	uint32_t want_w = s->width, want_h = s->height;
	if (s->kind == SURF_WAYLAND && s->wl_win) {
		if (s->wl_win->width > 0) want_w = (uint32_t)s->wl_win->width;
		if (s->wl_win->height > 0) want_h = (uint32_t)s->wl_win->height;
	}
	struct nx2_gl_owner owner = nx2_gl_current_owner();
	if (s->fbo_ready && s->owner.context != owner.context) {
		nx2_gl_drop_backing(s->owner, s->fbo, s->color_tex, s->ds_rb);
		s->fbo_ready = 0;
		s->frame.started = 0;
	}
	if (s->fbo_ready && s->frame.started)
		return 0;
	if (!want_w) want_w = 1;
	if (!want_h) want_h = 1;
	if ((uint64_t)want_w * want_h > INT32_MAX / 4)
		return -1;
	if (!s->fbo_ready) {
		s->width = want_w;
		s->height = want_h;
		s->fbo = nx2_gl_create_backing_fbo(want_w, want_h, &s->color_tex, &s->ds_rb);
		s->owner = owner;
		if (s->fbo)
			s->fbo_ready = 1;
	} else if (want_w != s->width || want_h != s->height) {
		if (nx2_gl_resize_backing_fbo(s->fbo, s->color_tex, s->ds_rb, want_w, want_h)) {
			/* A failed depth allocation may have already resized colour. */
			s->width = s->height = 0;
			return -1;
		}
		s->width = want_w;
		s->height = want_h;
	}
	return s->fbo_ready ? 0 : -1;
}

/* First draw call of a frame. A size set after eglMakeCurrent (without
 * another eglMakeCurrent) still applies to this frame. */
static void surface_begin_frame(struct nx2_gl_frame *f)
{
	struct nx2_egl_surface *s = (struct nx2_egl_surface *)((char *)f - offsetof(struct nx2_egl_surface, frame));
	f->started = 0;
	(void)surface_ensure_fbo(s);
	f->started = 1;
}

static void surface_free(struct nx2_egl_surface *s)
{
	if (s->fbo_ready)
		nx2_gl_drop_backing(s->owner, s->fbo, s->color_tex, s->ds_rb);
	wl_slot_free(&s->slots[0]);
	wl_slot_free(&s->slots[1]);
	wl_slot_free(&s->slots[2]);
	s->magic = 0;
	free(s);
}

/* eglDestroySurface of a surface that is still current (Qt closes a popup
 * from the main thread while its render thread owns it) takes effect when
 * the last context lets go of it. */
static void surface_unref(struct nx2_egl_surface *s)
{
	if (!s)
		return;
	pthread_mutex_lock(&egl_lock);
	int last = !--s->users && s->destroyed;
	pthread_mutex_unlock(&egl_lock);
	if (last)
		surface_free(s);
}

static void set_current_surfaces(struct nx2_egl_display *dpy, struct nx2_egl_surface *draw,
				 struct nx2_egl_surface *read)
{
	struct nx2_egl_surface *old_draw = tls_cur_draw, *old_read = tls_cur_read;
	pthread_mutex_lock(&egl_lock);
	if (draw)
		draw->users++;
	if (read)
		read->users++;
	pthread_mutex_unlock(&egl_lock);
	tls_cur_dpy = dpy;
	tls_cur_draw = draw;
	tls_cur_read = read;
	nx2_gl_set_frame(draw ? &draw->frame : NULL);
	surface_unref(old_draw);
	surface_unref(old_read);
}

/* ---- Standard EGL 1.5 API ---- */
__attribute__((visibility("default")))
EGLint eglGetError(void)
{
	EGLint e = tls_egl_err;
	tls_egl_err = EGL_SUCCESS;
	if (e == EGL_SUCCESS && h_eglGetError)
		return h_eglGetError();
	return e;
}

static EGLDisplay get_or_alloc_display(int plat, void *native_dpy)
{
	if (ensure_host_syms() != 0) {
		set_err(EGL_NOT_INITIALIZED);
		return EGL_NO_DISPLAY;
	}
	pthread_mutex_lock(&egl_lock);
	for (int i = 0; i < 16; i++) {
		if (dpy_pool[i].magic == DPY_MAGIC &&
		    dpy_pool[i].platform == plat &&
		    dpy_pool[i].native_dpy == native_dpy) {
			pthread_mutex_unlock(&egl_lock);
			set_err(EGL_SUCCESS);
			return (EGLDisplay)&dpy_pool[i];
		}
	}
	for (int i = 0; i < 16; i++) {
		if (dpy_pool[i].magic != DPY_MAGIC) {
			memset(&dpy_pool[i], 0, sizeof(dpy_pool[i]));
			dpy_pool[i].magic = DPY_MAGIC;
			dpy_pool[i].platform = plat;
			dpy_pool[i].native_dpy = native_dpy;
			pthread_mutex_unlock(&egl_lock);
			set_err(EGL_SUCCESS);
			return (EGLDisplay)&dpy_pool[i];
		}
	}
	pthread_mutex_unlock(&egl_lock);
	set_err(EGL_BAD_ALLOC);
	return EGL_NO_DISPLAY;
}

__attribute__((visibility("default")))
EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const EGLAttrib *attrib_list)
{
	(void)attrib_list;
	int p = PLAT_SURFACELESS;
	if (platform == EGL_PLATFORM_GBM_KHR)
		p = PLAT_GBM;
	else if (platform == EGL_PLATFORM_WAYLAND_KHR)
		p = PLAT_WAYLAND;
	else if (platform == EGL_PLATFORM_SURFACELESS_MESA)
		p = PLAT_SURFACELESS;
	else {
		set_err(EGL_BAD_PARAMETER);
		return EGL_NO_DISPLAY;
	}
	return get_or_alloc_display(p, native_display);
}

__attribute__((visibility("default")))
EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attrib_list)
{
	(void)attrib_list;
	return eglGetPlatformDisplay(platform, native_display, NULL);
}

__attribute__((visibility("default")))
EGLDisplay eglGetDisplay(void *display_id)
{
	if (!display_id)
		return get_or_alloc_display(PLAT_SURFACELESS, NULL);
	if (nx2_gbm_is_device(display_id))
		return get_or_alloc_display(PLAT_GBM, display_id);
	return get_or_alloc_display(PLAT_WAYLAND, display_id);
}

__attribute__((visibility("default")))
EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd)
		return EGL_FALSE;
	if (!nd->inited) {
		int maj = 1, min = 5;
		EGLDisplay hd = h_egl_acquire(&maj, &min);
		if (!hd) {
			set_err(EGL_NOT_INITIALIZED);
			return EGL_FALSE;
		}
		nd->host_dpy = hd;
		nd->maj = maj;
		nd->min = min;
		nd->default_cfg = NULL;
		nd->dummy_pbuf = EGL_NO_SURFACE;
		if (h_eglChooseConfig) {
			static const EGLint dflt[] = {
				EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
				EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
				EGL_NONE
			};
			EGLint n = 0;
			if (!h_eglChooseConfig(hd, dflt, &nd->default_cfg, 1, &n) || n < 1) {
				static const EGLint any_es2[] = {
					EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
					EGL_NONE
				};
				h_eglChooseConfig(hd, any_es2, &nd->default_cfg, 1, &n);
			}
		}
		nd->inited = 1;
	}
	if (major) *major = nd->maj;
	if (minor) *minor = nd->min;
	set_err(EGL_SUCCESS);
	return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglTerminate(EGLDisplay dpy)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd)
		return EGL_FALSE;
	if (nd->inited) {
		if (nd->dummy_pbuf != EGL_NO_SURFACE && h_eglDestroySurface) {
			h_eglDestroySurface(nd->host_dpy, nd->dummy_pbuf);
			nd->dummy_pbuf = EGL_NO_SURFACE;
		}
		nd->default_cfg = NULL;
		nd->inited = 0;
		if (h_egl_release)
			h_egl_release();
	}
	if (nd->wl_shm && W.proxy_destroy) {
		W.proxy_destroy(nd->wl_shm);
		nd->wl_shm = NULL;
	}
	if (nd->wl_reg && W.proxy_destroy) {
		W.proxy_destroy(nd->wl_reg);
		nd->wl_reg = NULL;
	}
	if (nd->wl_wrap && W.proxy_wrapper_destroy) {
		W.proxy_wrapper_destroy(nd->wl_wrap);
		nd->wl_wrap = NULL;
	}
	if (nd->wl_queue && W.event_queue_destroy) {
		W.event_queue_destroy(nd->wl_queue);
		nd->wl_queue = NULL;
	}
	set_err(EGL_SUCCESS);
	return EGL_TRUE;
}

__attribute__((visibility("default")))
const char *eglQueryString(EGLDisplay dpy, EGLint name)
{
	if (dpy == EGL_NO_DISPLAY && name == EGL_EXTENSIONS) {
		return "EGL_EXT_client_extensions EGL_EXT_platform_base "
		       "EGL_KHR_platform_gbm EGL_MESA_platform_gbm "
		       "EGL_KHR_platform_wayland EGL_EXT_platform_wayland "
		       "EGL_MESA_platform_surfaceless "
		       "EGL_EXT_device_base EGL_EXT_device_query "
		       "EGL_KHR_client_get_all_proc_addresses";
	}
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited) {
		set_err(EGL_NOT_INITIALIZED);
		return NULL;
	}
	if (name == EGL_EXTENSIONS) {
		static const char extensions[] =
		       "EGL_KHR_create_context EGL_KHR_surfaceless_context "
		       "EGL_KHR_no_config_context EGL_MESA_configless_context "
		       "EGL_KHR_image EGL_KHR_image_base "
		       "EGL_EXT_image_dma_buf_import EGL_EXT_image_dma_buf_import_modifiers "
		       "EGL_KHR_gl_texture_2D_image EGL_KHR_gl_renderbuffer_image "
		       /* No preserved back buffer. Legacy queries return age zero and
			* both damage entry points publish the full surface. */
		       "EGL_EXT_create_context_robustness EGL_EXT_present_opaque "
		       "EGL_KHR_get_all_proc_addresses";
		static const char fence[] = "EGL_KHR_fence_sync EGL_KHR_wait_sync ";
		static __thread char with_sync[sizeof(extensions) + sizeof(fence)];
		if (!h_eglCreateSync || !h_eglDestroySync || !h_eglClientWaitSync ||
		    !h_eglWaitSync || !h_eglGetSyncAttrib)
			return extensions;
		memcpy(with_sync, fence, sizeof(fence) - 1);
		memcpy(with_sync + sizeof(fence) - 1, extensions, sizeof(extensions));
		return with_sync;
	}
	if (name == EGL_CLIENT_APIS)
		return "OpenGL_ES OpenGL";
	if (name == EGL_VENDOR)
		return "NX2Linux OunceVK-GL (NVIDIA T239)";
	if (name == EGL_VERSION)
		return "1.5 NX2Linux-OunceVK";
	return h_eglQueryString ? h_eglQueryString(nd->host_dpy, name) : NULL;
}

__attribute__((visibility("default")))
EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited) {
		set_err(EGL_NOT_INITIALIZED);
		return EGL_FALSE;
	}
	return h_eglGetConfigs(nd->host_dpy, configs, config_size, num_config);
}

/* Host OunceVK-GL surfaceless display advertises EGL_PBUFFER_BIT, not
 * EGL_WINDOW_BIT. Translate guest EGL_WINDOW_BIT requests cleanly. */
__attribute__((visibility("default")))
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs,
			   EGLint config_size, EGLint *num_config)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited) {
		set_err(EGL_NOT_INITIALIZED);
		return EGL_FALSE;
	}
	EGLint filt[128];
	int out = 0;
	if (attrib_list) {
		for (int i = 0; attrib_list[i] != EGL_NONE && out < 124; i += 2) {
			EGLint k = attrib_list[i], v = attrib_list[i + 1];
			if (k == EGL_SURFACE_TYPE && v != EGL_DONT_CARE) {
				if (v & EGL_WINDOW_BIT)
					v = (v & ~EGL_WINDOW_BIT) | EGL_PBUFFER_BIT;
			} else if (k == EGL_NATIVE_VISUAL_ID) {
				/* Handled via synthetic DRM visual id in eglGetConfigAttrib */
				continue;
			}
			filt[out++] = k;
			filt[out++] = v;
		}
	}
	filt[out] = EGL_NONE;
	EGLBoolean ok = h_eglChooseConfig(nd->host_dpy, filt, configs, config_size, num_config);
	if (ok && num_config && *num_config == 0) {
		/* Relaxed fallback: pick any ES2-capable config */
		static const EGLint fallback[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
		ok = h_eglChooseConfig(nd->host_dpy, fallback, configs, config_size, num_config);
	}
	return ok;
}

__attribute__((visibility("default")))
EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited || !value) {
		set_err(EGL_BAD_PARAMETER);
		return EGL_FALSE;
	}
	if (attribute == EGL_NATIVE_VISUAL_ID) {
		EGLint alpha = 8;
		h_eglGetConfigAttrib(nd->host_dpy, config, EGL_ALPHA_SIZE, &alpha);
		*value = (EGLint)(alpha > 0 ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888);
		return EGL_TRUE;
	}
	EGLBoolean ok = h_eglGetConfigAttrib(nd->host_dpy, config, attribute, value);
	if (ok && attribute == EGL_SURFACE_TYPE)
		*value |= (EGL_WINDOW_BIT | EGL_PBUFFER_BIT);
	return ok;
}

__attribute__((visibility("default")))
EGLBoolean eglBindAPI(EGLenum api)
{
	if (ensure_host_syms() != 0)
		return EGL_FALSE;
	return h_eglBindAPI ? h_eglBindAPI(api) : EGL_TRUE;
}

__attribute__((visibility("default")))
EGLenum eglQueryAPI(void)
{
	if (ensure_host_syms() != 0 || !h_eglQueryAPI)
		return EGL_OPENGL_ES_API;
	return h_eglQueryAPI();
}

__attribute__((visibility("default")))
EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint *attrib_list)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited) {
		set_err(EGL_NOT_INITIALIZED);
		return EGL_NO_CONTEXT;
	}
	EGLContext c = h_eglCreateContext(nd->host_dpy, config, share_context, attrib_list);
	if (c == EGL_NO_CONTEXT && config == EGL_NO_CONFIG_KHR && nd->default_cfg)
		c = h_eglCreateContext(nd->host_dpy, nd->default_cfg, share_context, attrib_list);
	if (c && nx2_gl_register_context(c, share_context)) {
		h_eglDestroyContext(nd->host_dpy, c);
		set_err(EGL_BAD_ALLOC);
		return EGL_NO_CONTEXT;
	}
	return c;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited)
		return EGL_FALSE;
	if (!h_eglDestroyContext(nd->host_dpy, ctx))
		return EGL_FALSE;
	nx2_gl_destroy_context(ctx);
	return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, void *win, const EGLint *attrib_list)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited || !win) {
		set_err(EGL_BAD_PARAMETER);
		return EGL_NO_SURFACE;
	}
	struct nx2_egl_surface *s = calloc(1, sizeof(*s));
	if (!s) {
		set_err(EGL_BAD_ALLOC);
		return EGL_NO_SURFACE;
	}
	s->magic = SURF_MAGIC;
	s->frame.begin = surface_begin_frame;
	s->dpy = nd;
	if (nd->platform == PLAT_GBM || nx2_gbm_is_surface(win)) {
		uint32_t w = 1280, h = 720, fmt = 0;
		nx2_gbm_surface_dims(win, &w, &h, &fmt);
		s->kind = SURF_GBM;
		s->gbm_surf = win;
		s->width = w;
		s->height = h;
	} else {
		struct wl_egl_window *wlw = (struct wl_egl_window *)win;
		s->kind = SURF_WAYLAND;
		s->wl_win = wlw;
		s->width = wlw->width > 0 ? (uint32_t)wlw->width : 1;
		s->height = wlw->height > 0 ? (uint32_t)wlw->height : 1;
		/* As in Mesa: a configuration without alpha, or a program that
		 * says so. Games leave any alpha behind; older pictures shone
		 * through SuperTuxKart's menus. */
		EGLint alpha = 8;
		if (config && h_eglGetConfigAttrib)
			h_eglGetConfigAttrib(nd->host_dpy, config, EGL_ALPHA_SIZE, &alpha);
		s->opaque = alpha == 0;
		for (int i = 0; attrib_list && attrib_list[i] != EGL_NONE; i += 2)
			if (attrib_list[i] == EGL_PRESENT_OPAQUE_EXT && attrib_list[i + 1])
				s->opaque = 1;
	}
	set_err(EGL_SUCCESS);
	return (EGLSurface)s;
}

__attribute__((visibility("default")))
EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config, void *native_window,
					  const EGLAttrib *attrib_list)
{
	EGLint list[3] = { EGL_NONE };
	for (int i = 0; attrib_list && attrib_list[i] != EGL_NONE; i += 2)
		if (attrib_list[i] == EGL_PRESENT_OPAQUE_EXT) {
			list[0] = EGL_PRESENT_OPAQUE_EXT;
			list[1] = (EGLint)attrib_list[i + 1];
			list[2] = EGL_NONE;
		}
	return eglCreateWindowSurface(dpy, config, native_window, list);
}

__attribute__((visibility("default")))
EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config, void *native_window,
					     const EGLint *attrib_list)
{
	return eglCreateWindowSurface(dpy, config, native_window, attrib_list);
}

__attribute__((visibility("default")))
EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list)
{
	(void)config;
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited) {
		set_err(EGL_NOT_INITIALIZED);
		return EGL_NO_SURFACE;
	}
	uint32_t w = 1, h = 1;
	if (attrib_list) {
		for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
			if (attrib_list[i] == EGL_WIDTH && attrib_list[i + 1] > 0) w = (uint32_t)attrib_list[i + 1];
			if (attrib_list[i] == EGL_HEIGHT && attrib_list[i + 1] > 0) h = (uint32_t)attrib_list[i + 1];
		}
	}
	struct nx2_egl_surface *s = calloc(1, sizeof(*s));
	if (!s) {
		set_err(EGL_BAD_ALLOC);
		return EGL_NO_SURFACE;
	}
	s->magic = SURF_MAGIC;
	s->frame.begin = surface_begin_frame;
	s->kind = SURF_PBUFFER;
	s->dpy = nd;
	s->width = w;
	s->height = h;
	return (EGLSurface)s;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface)
{
	(void)dpy;
	struct nx2_egl_surface *s = (struct nx2_egl_surface *)surface;
	if (!s || s->magic != SURF_MAGIC || s->destroyed) {
		set_err(EGL_BAD_SURFACE);
		return EGL_FALSE;
	}
	pthread_mutex_lock(&egl_lock);
	s->destroyed = 1;
	s->wl_win = NULL;   /* the program frees its wl_egl_window next */
	int last = !s->users;
	pthread_mutex_unlock(&egl_lock);
	if (last)
		surface_free(s);
	return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited) {
		set_err(EGL_NOT_INITIALIZED);
		return EGL_FALSE;
	}
	struct nx2_egl_surface *d = draw, *r = read;
	if ((d && (d->magic != SURF_MAGIC || d->destroyed)) || (r && (r->magic != SURF_MAGIC || r->destroyed))) {
		set_err(EGL_BAD_SURFACE);
		return EGL_FALSE;
	}
	pin_thread();
	/* The outgoing context still owns its FBO namespace here. */
	if (nx2_gl_sync_dmabufs()) {
		set_err(EGL_BAD_ACCESS);
		return EGL_FALSE;
	}
	EGLBoolean ok = h_eglMakeCurrent(nd->host_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
	if (!ok && ctx != EGL_NO_CONTEXT && h_eglCreatePbufferSurface && nd->default_cfg) {
		pthread_mutex_lock(&egl_lock);
		if (nd->dummy_pbuf == EGL_NO_SURFACE) {
			static const EGLint pa[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
			nd->dummy_pbuf = h_eglCreatePbufferSurface(nd->host_dpy, nd->default_cfg, pa);
		}
		EGLSurface pb = nd->dummy_pbuf;
		pthread_mutex_unlock(&egl_lock);
		if (pb != EGL_NO_SURFACE)
			ok = h_eglMakeCurrent(nd->host_dpy, pb, pb, ctx);
	}
	if (!ok)
		return EGL_FALSE;
	nx2_gl_current_context(ctx);
	pthread_once(&tls_key_once, egl_init_tls_key);
	if (tls_cleanup_ready)
		pthread_setspecific(tls_cleanup_key, (void *)(uintptr_t)(ctx != EGL_NO_CONTEXT ? 1 : 0));
	if (ctx == EGL_NO_CONTEXT) {
		set_current_surfaces(NULL, NULL, NULL);
		return EGL_TRUE;
	}
	set_current_surfaces(nd, d, r);
	if (tls_cur_draw) {
		if (surface_ensure_fbo(tls_cur_draw)) {
			set_current_surfaces(NULL, NULL, NULL);
			h_eglMakeCurrent(nd->host_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			nx2_gl_current_context(NULL);
			set_err(EGL_BAD_ALLOC);
			return EGL_FALSE;
		}
		nx2_gl_set_default_fbo(tls_cur_draw->fbo, tls_cur_draw->width, tls_cur_draw->height);
	} else {
		nx2_gl_set_default_fbo(0, 0, 0);
	}
	return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	struct nx2_egl_surface *s = (struct nx2_egl_surface *)surface;
	if (!nd || !s || s->magic != SURF_MAGIC) {
		set_err(EGL_BAD_SURFACE);
		return EGL_FALSE;
	}
	if (s->dpy != nd || s != tls_cur_draw) {
		set_err(EGL_BAD_SURFACE);
		return EGL_FALSE;
	}
	if (nx2_gl_sync_dmabufs()) {
		set_err(EGL_BAD_ACCESS);
		return EGL_FALSE;
	}
	/* The picture keeps the size it was drawn at. A new window size waits
	 * for the next frame (surface_ensure_fbo). */
	if (!s->fbo_ready && surface_ensure_fbo(s)) {
		set_err(EGL_BAD_ALLOC);
		return EGL_FALSE;
	}
	s->frame.started = 0;

	if (s->kind == SURF_GBM && s->gbm_surf) {
		struct nx2_gbm_bo_info bi;
		if (nx2_gbm_surface_begin_swap(s->gbm_surf, &bi)) {
			set_err(EGL_BAD_ACCESS);
			return EGL_FALSE;
		}
		int ok = bi.vaddr && nx2_buffer_fits(s->width, s->height, bi.pitch, 0, bi.size) &&
			 !nx2_gl_readback_fbo(s->fbo, s->width, s->height, bi.vaddr, bi.pitch, 1,
					      bi.format == DRM_FORMAT_XRGB8888 || bi.format == DRM_FORMAT_ARGB8888);
		nx2_gbm_surface_finish_swap(s->gbm_surf, ok);
		if (!ok) {
			set_err(EGL_BAD_ALLOC);
			return EGL_FALSE;
		}
		return EGL_TRUE;
	}

	struct wl_egl_window *win = s->wl_win;
	if (s->kind == SURF_WAYLAND && win && win->surface) {
		struct wl_display *wd = (struct wl_display *)nd->native_dpy;
		if (nd->wl_queue && W.display_dispatch_queue_pending)
			W.display_dispatch_queue_pending(wd, nd->wl_queue);
		int idx = s->next_slot;
		/* A compositor can retain both old-size buffers during resize.
		 * Never overwrite either one before wl_buffer.release. */
		for (int n = 0; n < 3 && s->slots[idx].busy; n++)
			idx = (idx + 1) % 3;
		/* All three in use: wait for the compositor like Mesa. Dropping the
		 * frame would also drop Qt's frame callback with it (100 ms stall). */
		for (int n = 0; n < 50 && s->slots[idx].busy && nd->wl_queue && W.display_roundtrip_queue; n++) {
			if (W.display_roundtrip_queue(wd, nd->wl_queue) < 0)
				break;
			for (int k = 0; k < 3 && s->slots[idx].busy; k++)
				idx = (idx + 1) % 3;
			if (s->slots[idx].busy)
				usleep(1000);
		}
		struct wl_shm_slot *slot = &s->slots[idx];
		if (wl_slot_ensure(nd, slot, s->width, s->height, s->opaque) || !slot->data ||
		    nx2_gl_readback_fbo(s->fbo, s->width, s->height, slot->data, slot->stride, 1, 1)) {
			set_err(EGL_BAD_ALLOC);
			return EGL_FALSE;
		}
		{
			slot->busy = 1;
			s->next_slot = (idx + 1) % 3;
			struct wl_proxy *surf_p = (struct wl_proxy *)win->surface;
			W.proxy_marshal_flags(surf_p, 1 /* WL_SURFACE_ATTACH */, NULL, 1, 0, slot->wl_buf,
					      win->dx, win->dy);
			W.proxy_marshal_flags(surf_p, 9 /* WL_SURFACE_DAMAGE_BUFFER */, NULL, 4, 0,
					      0, 0, (int32_t)s->width, (int32_t)s->height);
			W.proxy_marshal_flags(surf_p, 6 /* WL_SURFACE_COMMIT */, NULL, 1, 0);
			if (W.display_flush && W.display_flush(wd) < 0 && errno != EAGAIN) {
				set_err(EGL_BAD_SURFACE);
				return EGL_FALSE;
			}
			win->attached_width = (int)s->width;
			win->attached_height = (int)s->height;
			win->dx = 0;
			win->dy = 0;
		}
		return EGL_TRUE;
	}
	return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n_rects)
{
	(void)rects;
	(void)n_rects;
	return eglSwapBuffers(dpy, surface);
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffersWithDamageEXT(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n_rects)
{
	(void)rects;
	(void)n_rects;
	return eglSwapBuffers(dpy, surface);
}

__attribute__((visibility("default")))
EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval)
{
	(void)dpy;
	(void)interval;
	return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value)
{
	(void)dpy;
	struct nx2_egl_surface *s = (struct nx2_egl_surface *)surface;
	if (!s || s->magic != SURF_MAGIC || !value) {
		set_err(EGL_BAD_SURFACE);
		return EGL_FALSE;
	}
	/* A query must not change the dimensions of the allocated FBO.
	 * Otherwise ensure_fbo misses the subsequent fullscreen resize. The
	 * new window size counts from the next frame on. */
	EGLint width = s->width, height = s->height;
	if (s->kind == SURF_WAYLAND && s->wl_win && !s->frame.started) {
		if (s->wl_win->width > 0) width = s->wl_win->width;
		if (s->wl_win->height > 0) height = s->wl_win->height;
	}
	switch (attribute) {
	case EGL_WIDTH: *value = width; return EGL_TRUE;
	case EGL_HEIGHT: *value = height; return EGL_TRUE;
	case EGL_RENDER_BUFFER: *value = EGL_BACK_BUFFER; return EGL_TRUE;
	case EGL_BUFFER_AGE_EXT: *value = 0; return EGL_TRUE;
	case EGL_PRESENT_OPAQUE_EXT: *value = s->opaque; return EGL_TRUE;
	default: *value = 0; return EGL_TRUE;
	}
}

__attribute__((visibility("default")))
EGLContext eglGetCurrentContext(void)
{
	return h_eglGetCurrentContext ? h_eglGetCurrentContext() : EGL_NO_CONTEXT;
}

__attribute__((visibility("default")))
EGLDisplay eglGetCurrentDisplay(void)
{
	return (EGLDisplay)tls_cur_dpy;
}

__attribute__((visibility("default")))
EGLSurface eglGetCurrentSurface(EGLint readdraw)
{
	return readdraw == 0x305A /* EGL_READ */ ? (EGLSurface)tls_cur_read : (EGLSurface)tls_cur_draw;
}

__attribute__((visibility("default")))
EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx, EGLint attribute, EGLint *value)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited)
		return EGL_FALSE;
	return h_eglQueryContext ? h_eglQueryContext(nd->host_dpy, ctx, attribute, value) : EGL_FALSE;
}

__attribute__((visibility("default")))
EGLBoolean eglWaitGL(void)
{
	if (nx2_gl_sync_dmabufs() || !h_eglWaitGL) {
		set_err(EGL_BAD_ACCESS);
		return EGL_FALSE;
	}
	return h_eglWaitGL();
}

__attribute__((visibility("default")))
EGLBoolean eglWaitNative(EGLint engine)
{
	if (!h_eglWaitNative) {
		set_err(EGL_BAD_ACCESS);
		return EGL_FALSE;
	}
	return h_eglWaitNative(engine);
}

__attribute__((visibility("default")))
EGLBoolean eglWaitClient(void)
{
	if (nx2_gl_sync_dmabufs() || !h_eglWaitClient) {
		set_err(EGL_BAD_ACCESS);
		return EGL_FALSE;
	}
	return h_eglWaitClient();
}

__attribute__((visibility("default")))
EGLBoolean eglReleaseThread(void)
{
	if (nx2_gl_sync_dmabufs() || (h_eglReleaseThread && !h_eglReleaseThread()))
		return EGL_FALSE;
	if (tls_cleanup_ready)
		pthread_setspecific(tls_cleanup_key, NULL);
	set_current_surfaces(NULL, NULL, NULL);
	nx2_gl_current_context(NULL);
	return EGL_TRUE;
}

/* ---- EGLImage (EGL_LINUX_DMA_BUF_EXT) & DMA-BUF format/modifier queries ---- */
static int supported_fourcc(uint32_t f)
{
	return f == DRM_FORMAT_ARGB8888 || f == DRM_FORMAT_XRGB8888 ||
	       f == DRM_FORMAT_ABGR8888 || f == DRM_FORMAT_XBGR8888;
}

static EGLImage create_dmabuf_image(const void *attrs, int narrow)
{
	/* Parse KHR EGLint and core EGLAttrib without truncating wide values.
	 * One plane. KWin and KPipeWire leave the modifier out for buffers
	 * with an implicit layout (DRM_FORMAT_MOD_INVALID): every buffer of
	 * nx2drm is linear, so that means linear here. Any other explicit
	 * modifier is refused. */
	int w = 0, h = 0, fd = -1, pitch = 0, offset = 0;
	uint32_t fourcc = 0, mod_lo = 0, mod_hi = 0;
	if (!attrs)
		goto invalid;
	for (size_t i = 0; ; i += 2) {
		const EGLint *a = attrs;
		const EGLAttrib *b = attrs;
		EGLAttrib key = narrow ? a[i] : b[i];
		if (key == EGL_NONE)
			break;
		EGLAttrib value = narrow ? a[i + 1] : b[i + 1];
		if (key == EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT || key == EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT) {
			/* 32 bits, negative as an EGLint */
			if (value < INT32_MIN || value > UINT32_MAX)
				goto invalid;
			*(key == EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT ? &mod_lo : &mod_hi) = (uint32_t)value;
			continue;
		}
		if (value < 0 || value > INT32_MAX)
			goto invalid;
		switch (key) {
		case EGL_WIDTH: w = value; break;
		case EGL_HEIGHT: h = value; break;
		case EGL_LINUX_DRM_FOURCC_EXT: fourcc = value; break;
		case EGL_DMA_BUF_PLANE0_FD_EXT: fd = value; break;
		case EGL_DMA_BUF_PLANE0_OFFSET_EXT: offset = value; break;
		case EGL_DMA_BUF_PLANE0_PITCH_EXT: pitch = value; break;
		/* hints for YUV formats, which are not offered here */
		case EGL_YUV_COLOR_SPACE_HINT_EXT:
		case EGL_SAMPLE_RANGE_HINT_EXT:
		case EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT:
		case EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT:
			break;
		case EGL_IMAGE_PRESERVED_KHR:
			if (value > EGL_TRUE)
				goto invalid;
			break;
		default:
			set_err(EGL_BAD_ATTRIBUTE);
			return EGL_NO_IMAGE;
		}
	}
	uint64_t modifier = (uint64_t)mod_hi << 32 | mod_lo;
	if ((modifier != DRM_FORMAT_MOD_LINEAR && modifier != DRM_FORMAT_MOD_INVALID) ||
	    !supported_fourcc(fourcc) || fd < 0 || (uint64_t)w * h > INT32_MAX / 4 ||
	    !nx2_buffer_fits(w, h, pitch, offset, SIZE_MAX))
		goto invalid;

	struct nx2_gbm_bo_info bi;
	struct nx2_dmabuf *map = nx2_gbm_map_dmabuf(fd, &bi);
	if (!map)
		goto invalid;
	if (!bi.vaddr || !nx2_buffer_fits(w, h, pitch, offset, bi.size)) {
		nx2_gbm_unmap_dmabuf(map);
		goto invalid;
	}
	struct nx2_egl_image *img = calloc(1, sizeof(*img));
	if (!img) {
		nx2_gbm_unmap_dmabuf(map);
		set_err(EGL_BAD_ALLOC);
		return EGL_NO_IMAGE;
	}
	img->magic = NX2_EGL_IMG_MAGIC;
	img->vaddr = (uint8_t *)bi.vaddr + offset;
	img->width = w;
	img->height = h;
	img->pitch = pitch;
	img->fourcc = fourcc;
	img->offset = offset;
	img->map = map;
	img->release = nx2_gbm_unmap_dmabuf;
	nx2_gl_publish_image(img);
	return (EGLImage)img;

invalid:
	set_err(EGL_BAD_PARAMETER);
	return EGL_NO_IMAGE;
}

__attribute__((visibility("default")))
EGLImage eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list)
{
	if (!check_dpy(dpy))
		return EGL_NO_IMAGE;
	if (!ctx && !buffer && target == EGL_LINUX_DMA_BUF_EXT)
		return create_dmabuf_image(attrib_list, 1);
	set_err(EGL_BAD_PARAMETER);
	return EGL_NO_IMAGE;
}

__attribute__((visibility("default")))
EGLImage eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLAttrib *attrib_list)
{
	if (!check_dpy(dpy))
		return EGL_NO_IMAGE;
	if (!ctx && !buffer && target == EGL_LINUX_DMA_BUF_EXT)
		return create_dmabuf_image(attrib_list, 0);
	set_err(EGL_BAD_PARAMETER);
	return EGL_NO_IMAGE;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroyImageKHR(EGLDisplay dpy, EGLImage image)
{
	if (!check_dpy(dpy) || nx2_gl_destroy_image(image)) {
		set_err(EGL_BAD_PARAMETER);
		return EGL_FALSE;
	}
	return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroyImage(EGLDisplay dpy, EGLImage image)
{
	return eglDestroyImageKHR(dpy, image);
}

__attribute__((visibility("default")))
EGLBoolean eglQueryDmaBufFormatsEXT(EGLDisplay dpy, EGLint max_formats, EGLint *formats, EGLint *num_formats)
{
	static const EGLint fmts[] = {
		(EGLint)DRM_FORMAT_XRGB8888,
		(EGLint)DRM_FORMAT_ARGB8888,
		(EGLint)DRM_FORMAT_XBGR8888,
		(EGLint)DRM_FORMAT_ABGR8888,
	};
	if (!check_dpy(dpy) || !num_formats)
		return EGL_FALSE;
	int n = (int)(sizeof(fmts) / sizeof(fmts[0]));
	if (!formats || max_formats <= 0) {
		*num_formats = n;
		return EGL_TRUE;
	}
	int c = max_formats < n ? max_formats : n;
	for (int i = 0; i < c; i++)
		formats[i] = fmts[i];
	*num_formats = c;
	return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglQueryDmaBufModifiersEXT(EGLDisplay dpy, EGLint format, EGLint max_modifiers,
				      uint64_t *modifiers, EGLBoolean *external_only, EGLint *num_modifiers)
{
	if (!check_dpy(dpy) || !num_modifiers || max_modifiers < 0 || !supported_fourcc(format))
		return EGL_FALSE;
	if (!modifiers || max_modifiers <= 0) {
		*num_modifiers = 1;
		return EGL_TRUE;
	}
	modifiers[0] = DRM_FORMAT_MOD_LINEAR;
	if (external_only)
		external_only[0] = EGL_FALSE;
	*num_modifiers = 1;
	return EGL_TRUE;
}

/* ---- Device query (KWin checks this to verify real hardware DRM GPU) ---- */
__attribute__((visibility("default")))
EGLBoolean eglQueryDisplayAttribEXT(EGLDisplay dpy, EGLint attribute, EGLAttrib *value)
{
	if (!check_dpy(dpy) || !value)
		return EGL_FALSE;
	if (attribute == EGL_DEVICE_EXT) {
		*value = (EGLAttrib)&dummy_device_obj;
		return EGL_TRUE;
	}
	return EGL_FALSE;
}

__attribute__((visibility("default")))
const char *eglQueryDeviceStringEXT(EGLDeviceEXT device, EGLint name)
{
	(void)device;
	if (name == EGL_EXTENSIONS)
		return "EGL_EXT_device_drm";
	if (name == EGL_DRM_DEVICE_FILE_EXT)
		return "/dev/dri/card0";
	return NULL;
}

/* ---- Sync objects ---- */
__attribute__((visibility("default")))
EGLSync eglCreateSync(EGLDisplay dpy, EGLenum type, const EGLAttrib *attrib_list)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited)
		return EGL_NO_SYNC;
	if (!h_eglCreateSync || !h_eglDestroySync || !h_eglClientWaitSync || !h_eglGetSyncAttrib) {
		set_err(EGL_BAD_MATCH);
		return EGL_NO_SYNC;
	}
	if (nx2_gl_sync_dmabufs()) {
		set_err(EGL_BAD_ACCESS);
		return EGL_NO_SYNC;
	}
	return h_eglCreateSync(nd->host_dpy, type, attrib_list);
}

__attribute__((visibility("default")))
EGLSync eglCreateSyncKHR(EGLDisplay dpy, EGLenum type, const EGLint *attrib_list)
{
	if (type != EGL_SYNC_FENCE || (attrib_list && *attrib_list != EGL_NONE)) {
		set_err(EGL_BAD_ATTRIBUTE);
		return EGL_NO_SYNC;
	}
	return eglCreateSync(dpy, type, NULL);
}

__attribute__((visibility("default")))
EGLBoolean eglDestroySync(EGLDisplay dpy, EGLSync sync)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited)
		return EGL_FALSE;
	if (!sync || !h_eglDestroySync) {
		set_err(EGL_BAD_PARAMETER);
		return EGL_FALSE;
	}
	return h_eglDestroySync(nd->host_dpy, sync);
}

__attribute__((visibility("default")))
EGLBoolean eglDestroySyncKHR(EGLDisplay dpy, EGLSync sync)
{
	return eglDestroySync(dpy, sync);
}

__attribute__((visibility("default")))
EGLint eglClientWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited)
		return 0;
	if (!sync || !h_eglClientWaitSync) {
		set_err(EGL_BAD_PARAMETER);
		return EGL_FALSE;
	}
	return h_eglClientWaitSync(nd->host_dpy, sync, flags, timeout);
}

__attribute__((visibility("default")))
EGLint eglClientWaitSyncKHR(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout)
{
	return eglClientWaitSync(dpy, sync, flags, timeout);
}

__attribute__((visibility("default")))
EGLBoolean eglWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited)
		return EGL_FALSE;
	if (!sync || !h_eglWaitSync) {
		set_err(EGL_BAD_PARAMETER);
		return EGL_FALSE;
	}
	return h_eglWaitSync(nd->host_dpy, sync, flags);
}

__attribute__((visibility("default")))
EGLint eglWaitSyncKHR(EGLDisplay dpy, EGLSync sync, EGLint flags)
{
	return (EGLint)eglWaitSync(dpy, sync, flags);
}

__attribute__((visibility("default")))
EGLBoolean eglGetSyncAttrib(EGLDisplay dpy, EGLSync sync, EGLint attribute, EGLAttrib *value)
{
	struct nx2_egl_display *nd = check_dpy(dpy);
	if (!nd || !nd->inited || !value)
		return EGL_FALSE;
	if (!sync || !h_eglGetSyncAttrib) {
		set_err(EGL_BAD_PARAMETER);
		return EGL_FALSE;
	}
	return h_eglGetSyncAttrib(nd->host_dpy, sync, attribute, value);
}

__attribute__((visibility("default")))
EGLBoolean eglGetSyncAttribKHR(EGLDisplay dpy, EGLSync sync, EGLint attribute, EGLint *value)
{
	EGLAttrib v = 0;
	EGLBoolean ok = eglGetSyncAttrib(dpy, sync, attribute, &v);
	if (ok && value)
		*value = (EGLint)v;
	return ok;
}

/* ---- eglGetProcAddress: resolves all EGL + GLES2/GLES3/OES/EXT functions ---- */
__attribute__((visibility("default")))
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname)
{
	if (!procname || !*procname)
		return NULL;
#define RET(fn) if (!strcmp(procname, #fn)) return (__eglMustCastToProperFunctionPointerType)fn
	RET(eglGetPlatformDisplay);
	RET(eglGetPlatformDisplayEXT);
	RET(eglGetDisplay);
	RET(eglInitialize);
	RET(eglTerminate);
	RET(eglGetError);
	RET(eglQueryString);
	RET(eglGetConfigs);
	RET(eglChooseConfig);
	RET(eglGetConfigAttrib);
	RET(eglBindAPI);
	RET(eglQueryAPI);
	RET(eglCreateContext);
	RET(eglDestroyContext);
	RET(eglCreateWindowSurface);
	RET(eglCreatePlatformWindowSurface);
	RET(eglCreatePlatformWindowSurfaceEXT);
	RET(eglCreatePbufferSurface);
	RET(eglDestroySurface);
	RET(eglMakeCurrent);
	RET(eglSwapBuffers);
	RET(eglSwapBuffersWithDamageKHR);
	RET(eglSwapBuffersWithDamageEXT);
	RET(eglSwapInterval);
	RET(eglQuerySurface);
	RET(eglGetCurrentContext);
	RET(eglGetCurrentDisplay);
	RET(eglGetCurrentSurface);
	RET(eglQueryContext);
	RET(eglWaitGL);
	RET(eglWaitNative);
	RET(eglWaitClient);
	RET(eglReleaseThread);
	RET(eglCreateImage);
	RET(eglCreateImageKHR);
	RET(eglDestroyImage);
	RET(eglDestroyImageKHR);
	RET(eglQueryDmaBufFormatsEXT);
	RET(eglQueryDmaBufModifiersEXT);
	RET(eglQueryDisplayAttribEXT);
	RET(eglQueryDeviceStringEXT);
	RET(eglCreateSync);
	RET(eglCreateSyncKHR);
	RET(eglDestroySync);
	RET(eglDestroySyncKHR);
	RET(eglClientWaitSync);
	RET(eglClientWaitSyncKHR);
	RET(eglWaitSync);
	RET(eglWaitSyncKHR);
	RET(eglGetSyncAttrib);
	RET(eglGetSyncAttribKHR);
#undef RET
	if (!strncmp(procname, "gl", 2))
		return (__eglMustCastToProperFunctionPointerType)nx2_gl_get_proc(procname);
	return NULL;
}
