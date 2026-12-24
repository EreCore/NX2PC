/* SPDX-License-Identifier: GPL-2.0-or-later
 * Host GPU bridge for Nintendo Switch 2 (Horizon OS / NVIDIA T239 Ampere).
 *
 * Bridges guest Linux Vulkan (via libvulkan_nx2.so ICD + nx2_hostcall) directly
 * to OunceVK (libouncevk.a / libouncevk-gl.a — Mesa NVK 26.2.2 for T239) in
 * the shared process address space with zero IPC or copy overhead.
 *
 * When NX2_WITH_OUNCEVK is not enabled (e.g. minimal bring-up probe NROs) or
 * NX2_GPU=sw is requested, cleanly reports unavailable so guest rendering
 * falls back to Multi-Core LLVMpipe / Softpipe.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "nx2gpu.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "../../gfx/guest/nx2_vk_policy.h"

#ifdef NX2_WITH_OUNCEVK
#include <switch.h>
#include <vulkan/vulkan.h>
#include <ouncevk/profile.h>
#ifdef NX2_WITH_OUNCEVK_GL
#include <switch2/services/gsv.h>
#include "frame_registration.h"
#include "egl_track.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#endif

typedef void (*vk_fn_t)(void);
extern VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion);
extern VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);
extern VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName);
extern VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName);
extern VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *pName);
extern VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t *pApiVersion);

static int gpu_ready;
static int gpu_disabled;
static struct nx2_gpu_info cached_info;

#ifdef NX2_WITH_OUNCEVK_GL
static Mutex egl_lock;
static int egl_lock_init;
static int egl_closing;
static EGLDisplay host_egl_dpy = EGL_NO_DISPLAY;
static int host_egl_maj, host_egl_min;
static int host_egl_refs;
static struct nx2_egl_tracker guest_egl;

static void ensure_shader_cache_dir(void)
{
	const char *cache = "sdmc:/switch/NX2PC/shader-cache";
	mkdir(cache, 0777);
	setenv("MESA_SHADER_CACHE_DIR", cache, 1);
	setenv("MESA_SHADER_CACHE_MAX_SIZE", "128M", 0);
}

/* The SDK records the opening thread in its default platform. Create and
 * terminate the display on the same native thread, before loading guest ELF.
 * Only log the return codes of service calls made by the SDK itself. */
static int gpu_opening;
#define TRACE_GPU(fn, args, call) \
	extern Result __real_##fn args; \
	Result __wrap_##fn args; \
	Result __wrap_##fn args { \
		Result rc = __real_##fn call; \
		if (__atomic_load_n(&gpu_opening, __ATOMIC_RELAXED)) \
			NX2_LOGI(GFX, 16311, "OunceVK " #fn " rc=%#x", rc); \
		return rc; \
	}
TRACE_GPU(nvInitialize, (void), ())
/* cpuwinOpen and nvkmd_nvgpu_native_runtime_open both request mode
 * 2 after acquiring GsvSync. The CPU window normally opens first. Save
 * the actual permitted mode even when its caller did not request it.
 * Never reinterpret a failed IPC as success, or share across generations. */
static Mutex frame_lock;
static struct nx2_frame_registration frame;
static __thread uint32_t sync_handle, sync_generation;
extern Result __real_gsvOpenSync(GsvSync *s);
extern Result __real_gsvRegisterFrame(u64 mode, u64 *out);
Result __wrap_gsvOpenSync(GsvSync *s);
Result __wrap_gsvRegisterFrame(u64 mode, u64 *out);

Result __wrap_gsvOpenSync(GsvSync *s)
{
	Result rc = __real_gsvOpenSync(s);
	sync_handle = R_SUCCEEDED(rc) ? s->s.session : 0;
	sync_generation = R_SUCCEEDED(rc) ? s->generation : 0;
	NX2_LOGI(GFX, 16316, "gsvOpenSync generation=%u rc=%#x", sync_generation, rc);
	return rc;
}

Result __wrap_gsvRegisterFrame(u64 mode, u64 *out)
{
	mutexLock(&frame_lock);
	int shared = nx2_frame_matches(&frame, sync_handle, sync_generation, mode);
	u64 permitted = 0;
	Result rc = 0;
	if (shared) {
		permitted = frame.permitted;
	} else {
		frame = (struct nx2_frame_registration){0};
		rc = __real_gsvRegisterFrame(mode, &permitted);
		if (R_SUCCEEDED(rc) && sync_handle)
			frame = (struct nx2_frame_registration){sync_handle, sync_generation, mode, permitted};
	}
	mutexUnlock(&frame_lock);
	if (R_SUCCEEDED(rc) && out)
		*out = permitted;
	sync_handle = 0;
	NX2_LOGI(GFX, 16317, "GSV frame %s generation=%u requested=%llu permitted=%llu rc=%#x",
		 shared ? "shared" : "register", sync_generation, (unsigned long long)mode,
		 (unsigned long long)permitted, rc);
	return rc;
}
TRACE_GPU(gsvOpenGpu, (GsvGpu *g), (g))
TRACE_GPU(gsvGpuOpenWorker, (GsvGpu *g, u32 slot, Event *e), (g, slot, e))
TRACE_GPU(gsvGpuRegisterClient, (GsvGpu *g, u64 name, u8 *c), (g, name, c))
TRACE_GPU(gsvGpuCreateVm, (GsvGpu *g, u32 *vm), (g, vm))
TRACE_GPU(gsvRegisterVm, (u32 vm), (vm))
#undef TRACE_GPU

static void EGLAPIENTRY gpu_debug(EGLenum err, const char *cmd, EGLint type,
				  EGLLabelKHR thread, EGLLabelKHR obj, const char *msg)
{
	(void)type; (void)thread; (void)obj;
	NX2_LOGW(GFX, 16312, "OunceVK %.48s %#x %.180s", cmd ? cmd : "EGL", err, msg ? msg : "-");
}

static void *nx2gpu_egl_acquire(int *out_maj, int *out_min)
{
	if (!egl_lock_init) {
		mutexInit(&egl_lock);
		__atomic_store_n(&egl_lock_init, 1, __ATOMIC_RELEASE);
	}
	mutexLock(&egl_lock);
	if (__atomic_load_n(&egl_closing, __ATOMIC_ACQUIRE)) {
		mutexUnlock(&egl_lock);
		return NULL;
	}
	if (host_egl_dpy == EGL_NO_DISPLAY) {
		/* Do not reopen a failed native backend on a guest worker. */
		if (!__atomic_load_n(&gpu_opening, __ATOMIC_RELAXED)) {
			mutexUnlock(&egl_lock);
			return NULL;
		}
		ensure_shader_cache_dir();
		uint64_t t0 = nx2h_monotonic_ns();
		const char *dpy_mode = "default-nwindow";
		EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
		if (d == EGL_NO_DISPLAY) {
			NX2_LOGW(GFX, 16305, "OunceVK-GL: eglGetDisplay(DEFAULT) failed (err=%#x)",
				 (unsigned)eglGetError());
			mutexUnlock(&egl_lock);
			return NULL;
		}
		int maj = 0, min = 0;
		if (!eglInitialize(d, &maj, &min)) {
			NX2_LOGW(GFX, 16306, "OunceVK-GL: eglInitialize(%s) failed (err=%#x)",
				 dpy_mode, (unsigned)eglGetError());
			mutexUnlock(&egl_lock);
			return NULL;
		}
		host_egl_maj = maj;
		host_egl_min = min;
		__atomic_store_n(&host_egl_dpy, d, __ATOMIC_RELEASE);
		const char *vend = eglQueryString(d, EGL_VENDOR);
		const char *ver = eglQueryString(d, EGL_VERSION);
		const char *apis = eglQueryString(d, EGL_CLIENT_APIS);
		NX2_LOGI(GFX, 16307,
			 "OunceVK-GL EGL %d.%d ready on NVIDIA T239 (%s) in %.1f ms (vendor=%s version=%s apis=%s)",
			 maj, min, dpy_mode, (nx2h_monotonic_ns() - t0) / 1e6,
			 vend ? vend : "?", ver ? ver : "?", apis ? apis : "?");
	}
	host_egl_refs++;
	if (out_maj) *out_maj = host_egl_maj;
	if (out_min) *out_min = host_egl_min;
	EGLDisplay ret = host_egl_dpy;
	mutexUnlock(&egl_lock);
	return (void *)ret;
}

static void nx2gpu_egl_release(void)
{
	if (!__atomic_load_n(&egl_lock_init, __ATOMIC_ACQUIRE))
		return;
	mutexLock(&egl_lock);
	if (host_egl_refs > 0)
		host_egl_refs--;
	/* Keep host_egl_dpy alive until nx2h_gpu_fini() so concurrent KDE processes
	 * (KWin, plasmashell, systemsettings, Firefox) never tear down each other's GPU. */
	mutexUnlock(&egl_lock);
}

static int track_egl_handle(struct nx2_egl_handle_list *list, EGLDisplay dpy, void *h)
{
	if (!h || !__atomic_load_n(&egl_lock_init, __ATOMIC_ACQUIRE))
		return 0;
	int keep = 0;
	mutexLock(&egl_lock);
	if (!__atomic_load_n(&egl_closing, __ATOMIC_ACQUIRE) && dpy == host_egl_dpy && dpy != EGL_NO_DISPLAY)
		keep = nx2_egl_list_add(list, h) == 0;
	mutexUnlock(&egl_lock);
	return keep;
}

static void untrack_egl_handle(struct nx2_egl_handle_list *list, const void *h)
{
	if (!h || !__atomic_load_n(&egl_lock_init, __ATOMIC_ACQUIRE))
		return;
	mutexLock(&egl_lock);
	nx2_egl_list_remove(list, h);
	mutexUnlock(&egl_lock);
}

static EGLContext guest_egl_create_context(EGLDisplay dpy, EGLConfig config, EGLContext share,
					   const EGLint *attrib_list)
{
	if (__atomic_load_n(&egl_closing, __ATOMIC_ACQUIRE))
		return EGL_NO_CONTEXT;
	EGLContext c = eglCreateContext(dpy, config, share, attrib_list);
	if (c != EGL_NO_CONTEXT && !track_egl_handle(&guest_egl.ctxs, dpy, (void *)c)) {
		eglDestroyContext(dpy, c);
		return EGL_NO_CONTEXT;
	}
	return c;
}

static EGLBoolean guest_egl_destroy_context(EGLDisplay dpy, EGLContext ctx)
{
	untrack_egl_handle(&guest_egl.ctxs, (const void *)ctx);
	return eglDestroyContext(dpy, ctx);
}

static EGLBoolean guest_egl_make_current(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
	if (__atomic_load_n(&egl_closing, __ATOMIC_ACQUIRE) &&
	    (draw != EGL_NO_SURFACE || read != EGL_NO_SURFACE || ctx != EGL_NO_CONTEXT))
		return EGL_FALSE;
	return eglMakeCurrent(dpy, draw, read, ctx);
}

static EGLSurface guest_egl_create_pbuffer_surface(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list)
{
	if (__atomic_load_n(&egl_closing, __ATOMIC_ACQUIRE))
		return EGL_NO_SURFACE;
	EGLSurface s = eglCreatePbufferSurface(dpy, config, attrib_list);
	if (s != EGL_NO_SURFACE && !track_egl_handle(&guest_egl.surfs, dpy, (void *)s)) {
		eglDestroySurface(dpy, s);
		return EGL_NO_SURFACE;
	}
	return s;
}

static EGLBoolean guest_egl_destroy_surface(EGLDisplay dpy, EGLSurface surface)
{
	untrack_egl_handle(&guest_egl.surfs, (const void *)surface);
	return eglDestroySurface(dpy, surface);
}

static EGLSync guest_egl_create_sync(EGLDisplay dpy, EGLenum type, const EGLAttrib *attrib_list)
{
	if (__atomic_load_n(&egl_closing, __ATOMIC_ACQUIRE))
		return EGL_NO_SYNC;
	EGLSync s = eglCreateSync(dpy, type, attrib_list);
	if (s != EGL_NO_SYNC && !track_egl_handle(&guest_egl.syncs, dpy, (void *)s)) {
		eglDestroySync(dpy, s);
		return EGL_NO_SYNC;
	}
	return s;
}

static EGLBoolean guest_egl_destroy_sync(EGLDisplay dpy, EGLSync sync)
{
	untrack_egl_handle(&guest_egl.syncs, (const void *)sync);
	return eglDestroySync(dpy, sync);
}

static EGLSyncKHR guest_egl_create_sync_khr(EGLDisplay dpy, EGLenum type, const EGLint *attrib_list)
{
	if (__atomic_load_n(&egl_closing, __ATOMIC_ACQUIRE))
		return EGL_NO_SYNC_KHR;
	PFNEGLCREATESYNCKHRPROC fn = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
	if (!fn)
		return EGL_NO_SYNC_KHR;
	EGLSyncKHR s = fn(dpy, type, attrib_list);
	if (s != EGL_NO_SYNC_KHR && !track_egl_handle(&guest_egl.syncs, dpy, (void *)s)) {
		eglDestroySync(dpy, (EGLSync)s);
		return EGL_NO_SYNC_KHR;
	}
	return s;
}

static EGLSyncKHR guest_egl_create_sync64_khr(EGLDisplay dpy, EGLenum type, const EGLAttribKHR *attrib_list)
{
	if (__atomic_load_n(&egl_closing, __ATOMIC_ACQUIRE))
		return EGL_NO_SYNC_KHR;
	PFNEGLCREATESYNC64KHRPROC fn = (PFNEGLCREATESYNC64KHRPROC)eglGetProcAddress("eglCreateSync64KHR");
	if (!fn)
		return EGL_NO_SYNC_KHR;
	EGLSyncKHR s = fn(dpy, type, attrib_list);
	if (s != EGL_NO_SYNC_KHR && !track_egl_handle(&guest_egl.syncs, dpy, (void *)s)) {
		eglDestroySync(dpy, (EGLSync)s);
		return EGL_NO_SYNC_KHR;
	}
	return s;
}

static EGLBoolean guest_egl_destroy_sync_khr(EGLDisplay dpy, EGLSyncKHR sync)
{
	untrack_egl_handle(&guest_egl.syncs, (const void *)sync);
	PFNEGLDESTROYSYNCKHRPROC fn = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
	return fn ? fn(dpy, sync) : eglDestroySync(dpy, (EGLSync)sync);
}

static __eglMustCastToProperFunctionPointerType guest_egl_get_proc_address(const char *procname)
{
	if (!procname || !*procname)
		return NULL;
	if (!strcmp(procname, "eglCreateContext"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_create_context;
	if (!strcmp(procname, "eglDestroyContext"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_destroy_context;
	if (!strcmp(procname, "eglMakeCurrent"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_make_current;
	if (!strcmp(procname, "eglCreatePbufferSurface"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_create_pbuffer_surface;
	if (!strcmp(procname, "eglDestroySurface"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_destroy_surface;
	if (!strcmp(procname, "eglCreateSync"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_create_sync;
	if (!strcmp(procname, "eglDestroySync"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_destroy_sync;
	if (!strcmp(procname, "eglCreateSyncKHR"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_create_sync_khr;
	if (!strcmp(procname, "eglCreateSync64KHR"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_create_sync64_khr;
	if (!strcmp(procname, "eglDestroySyncKHR"))
		return (__eglMustCastToProperFunctionPointerType)guest_egl_destroy_sync_khr;
	return eglGetProcAddress(procname);
}

static void drain_wait_client(void) { (void)eglWaitClient(); }

static int drain_destroy_sync(void *dpy, void *h)
{
	EGLBoolean ok = eglDestroySync((EGLDisplay)dpy, (EGLSync)h);
	if (!ok)
		NX2_LOGW(GFX, 16330, "leaked eglDestroySync(%p) rc=%#x", h, (unsigned)eglGetError());
	return ok ? 1 : 0;
}

static int drain_destroy_ctx(void *dpy, void *h)
{
	EGLBoolean ok = eglDestroyContext((EGLDisplay)dpy, (EGLContext)h);
	if (!ok)
		NX2_LOGW(GFX, 16331, "leaked eglDestroyContext(%p) rc=%#x", h, (unsigned)eglGetError());
	return ok ? 1 : 0;
}

static int drain_destroy_surf(void *dpy, void *h)
{
	EGLBoolean ok = eglDestroySurface((EGLDisplay)dpy, (EGLSurface)h);
	if (!ok)
		NX2_LOGW(GFX, 16332, "leaked eglDestroySurface(%p) rc=%#x", h, (unsigned)eglGetError());
	return ok ? 1 : 0;
}
#endif

static int nx2gpu_read_profile(uint64_t *execs, uint64_t *flushes, uint64_t *submit_us, uint64_t *submit_cnt)
{
	struct ouncevk_profile p;
	if (!ouncevk_profile_read(&p, false))
		return -1;
	if (execs) *execs = p.execs;
	if (flushes) *flushes = p.flushes;
	if (submit_us) *submit_us = p.timers[OUNCEVK_PROFILE_SUBMIT].total_us;
	if (submit_cnt) *submit_cnt = p.timers[OUNCEVK_PROFILE_SUBMIT].count;
	return 0;
}

int nx2h_gpu_init(void)
{
	if (gpu_disabled)
		return -1;
	if (gpu_ready)
		return 0;
	const char *env = getenv("NX2_GPU");
	if (env && !strcmp(env, "sw")) {
		gpu_disabled = 1;
		NX2_LOGI(GFX, 16301, "GPU hardware acceleration disabled by NX2_GPU=sw");
		return -1;
	}
	uint32_t ver = VK_API_VERSION_1_1;
	VkResult version_rc = vkEnumerateInstanceVersion(&ver);
	memset(&cached_info, 0, sizeof(cached_info));
	cached_info.abi_version = NX2_GPU_ABI_VERSION;
	cached_info.flags = NX2_GPU_FLAG_OUNCEVK;
	if (version_rc == VK_SUCCESS)
		cached_info.flags |= NX2_GPU_FLAG_VULKAN;
	else
		NX2_LOGW(GFX, 16318, "vkEnumerateInstanceVersion rc=%d", (int)version_rc);
#ifdef NX2_WITH_OUNCEVK_GL
	/* No EGL here: at boot the console (libounce's CPU window) holds the
	 * process's single GSV GPU session, so OunceVK's own gsvOpenGpu was
	 * refused (hardware session 37: 0x200f3, three tries, EGL 0x3001). The
	 * display opens with the screen, after the framebuffer is closed
	 * (nx2h_gpu_present_open, called by the terminal before a graphical
	 * session). */
	if (!egl_lock_init) {
		mutexInit(&egl_lock);
		__atomic_store_n(&egl_lock_init, 1, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&egl_closing, 0, __ATOMIC_RELEASE);
	NX2_LOGI(GFX, 16313, "EGL deferred until the screen leaves the CPU framebuffer");
#endif
	cached_info.api_version = ver;
	cached_info.vendor_id = 0x10deu;   /* NVIDIA */
	cached_info.device_id = 0x0808u;   /* T239 Ampere */
	snprintf(cached_info.backend, sizeof(cached_info.backend),
#ifdef NX2_WITH_OUNCEVK_GL
		 "ouncevk-gl"
#else
		 "ouncevk"
#endif
	);
	snprintf(cached_info.device_name, sizeof(cached_info.device_name), "NVIDIA T239 (OunceVK NVK)");
	snprintf(cached_info.driver_info, sizeof(cached_info.driver_info),
		 "OunceVK NVK%s Mesa 26.2.2 (Vulkan %u.%u.%u, NX2 %s)",
#ifdef NX2_WITH_OUNCEVK_GL
		 "+GL",
#else
		 "",
#endif
		 VK_API_VERSION_MAJOR(ver), VK_API_VERSION_MINOR(ver), VK_API_VERSION_PATCH(ver),
		 NX2_VERSION);
	gpu_ready = 1;
	NX2_LOGI(GFX, 16300, "GPU bridge registered: %s (%s), EGL initialized=%d", cached_info.device_name, cached_info.driver_info,
		 !!(cached_info.flags & NX2_GPU_FLAG_EGL_GLES));
	return 0;
}

void nx2h_gpu_thread_fini(void)
{
#ifdef NX2_WITH_OUNCEVK_GL
	if (!__atomic_load_n(&egl_lock_init, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&host_egl_dpy, __ATOMIC_ACQUIRE) == EGL_NO_DISPLAY)
		return;
	mutexLock(&egl_lock);
	EGLDisplay d = host_egl_dpy;
	if (d != EGL_NO_DISPLAY &&
	    (eglGetCurrentContext() != EGL_NO_CONTEXT ||
	     eglGetCurrentSurface(EGL_DRAW) != EGL_NO_SURFACE ||
	     eglGetCurrentSurface(EGL_READ) != EGL_NO_SURFACE))
		eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	mutexUnlock(&egl_lock);
	eglReleaseThread();
#endif
}

void nx2h_gpu_info(struct nx2_gpu_info *out)
{
	if (!out)
		return;
	if (!gpu_ready && !gpu_disabled)
		nx2h_gpu_init();
	if (gpu_ready) {
		*out = cached_info;
	} else {
		memset(out, 0, sizeof(*out));
		out->abi_version = NX2_GPU_ABI_VERSION;
		snprintf(out->backend, sizeof(out->backend), "none");
		snprintf(out->device_name, sizeof(out->device_name), "Software Fallback");
	}
}

/* ---- Vulkan devices of guest programs ----
 * One GPU serves them and the desktop's OpenGL. Firefox Ounce runs both on
 * this driver and console (gx/host_nx.c, vkw_create_device), and found the
 * rules: one device at a time is made or ended, 300 ms apart (five within a
 * tenth of a second lost the GPU for everybody), a few at most, and one ends
 * only when its work is done. Every step is on the card before it happens.
 * Allocation callbacks are the guest's code, which cannot run in the host's
 * context: the driver uses its own memory. */
#define GUEST_DEVICES 4
#define GUEST_DEVICE_GAP_NS 300000000ULL
static Mutex guest_vk_lock;
static int guest_vk_alive;
static u64 guest_vk_last;
static PFN_vkCreateDevice drv_create_device;
static VkDevice guest_devices[GUEST_DEVICES];

/* Lock held across both the delay and the driver call. */
static void guest_device_gap(void)
{
	u64 since = nx2h_monotonic_ns() - guest_vk_last;
	if (guest_vk_last && since < GUEST_DEVICE_GAP_NS)
		nx2h_sleep_ns(GUEST_DEVICE_GAP_NS - since);
}

static VKAPI_ATTR VkResult VKAPI_CALL guest_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *info,
							  const VkAllocationCallbacks *alloc, VkDevice *out)
{
	(void)alloc;
	/* Also protect an old guest ICD from the disk that still honors the
	 * environment override. Never dereference guest pointers on refusal. */
	if (!nx2_vk_devices_allowed(cached_info.flags)) {
		NX2_OP(GFX, 16358, "guest vkCreateDevice blocked before driver entry (S73)");
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	mutexLock(&guest_vk_lock);
	if (guest_vk_alive >= GUEST_DEVICES) {
		NX2_LOGW(GFX, 16352, "guest Vulkan: a device refused, %d are in use", guest_vk_alive);
		mutexUnlock(&guest_vk_lock);
		return VK_ERROR_TOO_MANY_OBJECTS;
	}
	guest_device_gap();
	NX2_OP(GFX, 16350, "guest Vulkan: vkCreateDevice (%u extensions, %d in use)",
	       info ? info->enabledExtensionCount : 0, guest_vk_alive);
	nx2diag_flush(1);
	VkResult r = drv_create_device(pd, info, NULL, out);
	guest_vk_last = nx2h_monotonic_ns();
	if (r == VK_SUCCESS)
		guest_devices[guest_vk_alive++] = *out;
	/* A buffered success used to be indistinguishable from dying in the
	 * driver when the loader failed before the next probe (S73). */
	NX2_OP(GFX, 16351, "guest Vulkan: vkCreateDevice returned %d, device=%p (%d in use)",
	       r, r == VK_SUCCESS ? (void *)*out : NULL, guest_vk_alive);
	mutexUnlock(&guest_vk_lock);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL guest_destroy_device(VkDevice dev, const VkAllocationCallbacks *alloc)
{
	(void)alloc;
	if (!dev)
		return;
	mutexLock(&guest_vk_lock);
	int slot = 0;
	while (slot < guest_vk_alive && guest_devices[slot] != dev)
		slot++;
	if (slot == guest_vk_alive) {
		NX2_LOGW(GFX, 16354, "guest Vulkan: refusing unknown device %p", (void *)dev);
		mutexUnlock(&guest_vk_lock);
		return;
	}
	/* Resolve on this device. A different guest can be building a dispatch
	 * table at the same time or use the instance version of DestroyDevice. */
	PFN_vkDeviceWaitIdle wait_idle = (PFN_vkDeviceWaitIdle)vkGetDeviceProcAddr(dev, "vkDeviceWaitIdle");
	PFN_vkDestroyDevice destroy = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(dev, "vkDestroyDevice");
	if (!wait_idle || !destroy) {
		NX2_LOGE(GFX, 16355, "guest Vulkan: missing wait/destroy for %p, device retained", (void *)dev);
		mutexUnlock(&guest_vk_lock);
		return;
	}
	guest_device_gap();
	NX2_OP(GFX, 16353, "guest Vulkan: vkDeviceWaitIdle %p", (void *)dev);
	nx2diag_flush(1);
	VkResult idle = wait_idle(dev);
	NX2_OP(GFX, 16356, "guest Vulkan: vkDestroyDevice %p (idle %d)", (void *)dev, idle);
	nx2diag_flush(1);
	destroy(dev, NULL);
	guest_devices[slot] = guest_devices[--guest_vk_alive];
	NX2_OP(GFX, 16357, "guest Vulkan: device destroyed (%d in use)", guest_vk_alive);
	guest_vk_last = nx2h_monotonic_ns();
	mutexUnlock(&guest_vk_lock);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL guest_device_proc(VkDevice dev, const char *name)
{
	if (!strcmp(name, "vkCreateDevice"))
		return NULL;   /* not a device-level command */
	PFN_vkVoidFunction fn = vkGetDeviceProcAddr(dev, name);
	if (fn && !strcmp(name, "vkDestroyDevice"))
		return (PFN_vkVoidFunction)guest_destroy_device;
	if (fn && !strcmp(name, "vkGetDeviceProcAddr"))
		return (PFN_vkVoidFunction)guest_device_proc;
	return fn;
}

static PFN_vkVoidFunction guest_wrap_proc(PFN_vkVoidFunction fn, const char *name)
{
	if (fn && !strcmp(name, "vkCreateDevice")) {
		/* Single built-in ICD, no per-instance driver selection. */
		mutexLock(&guest_vk_lock);
		if (!drv_create_device)
			drv_create_device = (PFN_vkCreateDevice)fn;
		mutexUnlock(&guest_vk_lock);
		return (PFN_vkVoidFunction)guest_create_device;
	}
	if (fn && !strcmp(name, "vkDestroyDevice"))
		return (PFN_vkVoidFunction)guest_destroy_device;
	if (fn && !strcmp(name, "vkGetDeviceProcAddr"))
		return (PFN_vkVoidFunction)guest_device_proc;
	return fn;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL guest_instance_proc(VkInstance inst, const char *name)
{
	return guest_wrap_proc(vk_icdGetInstanceProcAddr(inst, name), name);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL guest_physical_proc(VkInstance inst, const char *name)
{
	return guest_wrap_proc(vk_icdGetPhysicalDeviceProcAddr(inst, name), name);
}

void nx2h_gpu_fini(void)
{
	if (!gpu_ready)
		return;
	struct ouncevk_profile p;
	if (ouncevk_profile_read(&p, false)) {
		NX2_LOGI(GFX, 16309, "OunceVK stats at exit: execs=%llu flushes=%llu submits=%llu",
			 (unsigned long long)p.execs, (unsigned long long)p.flushes,
			 (unsigned long long)p.timers[OUNCEVK_PROFILE_SUBMIT].count);
	}
#ifdef NX2_WITH_OUNCEVK_GL
	__atomic_store_n(&gpu_opening, 0, __ATOMIC_RELEASE);
	if (__atomic_load_n(&egl_lock_init, __ATOMIC_ACQUIRE))
		__atomic_store_n(&egl_closing, 1, __ATOMIC_RELEASE);
	nx2h_gpu_present_close();   /* the screen's surface and context first */
	for (;;) {
		VkDevice dev = VK_NULL_HANDLE;
		mutexLock(&guest_vk_lock);
		if (guest_vk_alive > 0)
			dev = guest_devices[0];
		mutexUnlock(&guest_vk_lock);
		if (!dev)
			break;
		guest_destroy_device(dev, NULL);
	}
	if (__atomic_load_n(&egl_lock_init, __ATOMIC_ACQUIRE)) {
		mutexLock(&egl_lock);
		EGLDisplay d = host_egl_dpy;
		int leaked_refs = host_egl_refs;
		size_t leaked_syncs = guest_egl.syncs.len;
		size_t leaked_ctxs = guest_egl.ctxs.len;
		size_t leaked_surfs = guest_egl.surfs.len;
		struct nx2_egl_tracker drained = guest_egl;
		guest_egl = (struct nx2_egl_tracker){0};
		mutexUnlock(&egl_lock);
		if (d != EGL_NO_DISPLAY) {
			if (eglGetCurrentContext() != EGL_NO_CONTEXT ||
			    eglGetCurrentSurface(EGL_DRAW) != EGL_NO_SURFACE ||
			    eglGetCurrentSurface(EGL_READ) != EGL_NO_SURFACE)
				eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			if (leaked_syncs || leaked_ctxs || leaked_surfs) {
				size_t fail = 0;
				NX2_LOGW(GFX, 16329,
					 "cleaning leaked guest EGL objects at exit: refs=%d syncs=%zu ctxs=%zu surfs=%zu",
					 leaked_refs, leaked_syncs, leaked_ctxs, leaked_surfs);
				size_t destroyed = nx2_egl_tracker_drain(&drained, (void *)d,
									 drain_wait_client,
									 drain_destroy_sync,
									 drain_destroy_ctx,
									 drain_destroy_surf, &fail);
				NX2_LOGI(GFX, 16333, "cleaned %zu leaked guest EGL object(s) (failures=%zu)",
					 destroyed, fail);
			} else {
				nx2_egl_tracker_reset(&drained);
			}
			NX2_OP(GFX, 16314, "terminate main EGL display, refs=%d", leaked_refs);
			if (!eglTerminate(d))
				NX2_LOGW(GFX, 16315, "eglTerminate failed rc=%#x", (unsigned)eglGetError());
			PFNEGLDEBUGMESSAGECONTROLKHRPROC debug =
				(PFNEGLDEBUGMESSAGECONTROLKHRPROC)eglGetProcAddress("eglDebugMessageControlKHR");
			if (debug)
				debug(NULL, NULL);
			eglReleaseThread();
			mutexLock(&egl_lock);
			__atomic_store_n(&host_egl_dpy, EGL_NO_DISPLAY, __ATOMIC_RELEASE);
			host_egl_refs = 0;
			mutexUnlock(&egl_lock);
		} else {
			nx2_egl_tracker_reset(&drained);
		}
	}
#endif
	gpu_ready = 0;
}

void *nx2h_gpu_symbol(const char *name)
{
	if (!name || !*name)
		return NULL;
	if (!gpu_ready && nx2h_gpu_init() != 0)
		return NULL;
	if (!strcmp(name, "vk_icdNegotiateLoaderICDInterfaceVersion"))
		return (void *)vk_icdNegotiateLoaderICDInterfaceVersion;
	if (!strcmp(name, "vk_icdGetInstanceProcAddr"))
		return (void *)guest_instance_proc;
	if (!strcmp(name, "vk_icdGetPhysicalDeviceProcAddr"))
		return (void *)guest_physical_proc;
	if (!strcmp(name, "vkGetInstanceProcAddr"))
		return (void *)guest_instance_proc;
	if (!strcmp(name, "vkGetDeviceProcAddr"))
		return (void *)guest_device_proc;
	if (!strcmp(name, "nx2gpu_read_profile"))
		return (void *)nx2gpu_read_profile;
#ifdef NX2_WITH_OUNCEVK_GL
	if (!strcmp(name, "nx2gpu_egl_acquire"))
		return (void *)nx2gpu_egl_acquire;
	if (!strcmp(name, "nx2gpu_egl_release"))
		return (void *)nx2gpu_egl_release;
	if (!strcmp(name, "eglGetProcAddress"))
		return (void *)guest_egl_get_proc_address;
	if (!strcmp(name, "eglGetError"))
		return (void *)eglGetError;
	if (!strcmp(name, "eglQueryString"))
		return (void *)eglQueryString;
	if (!strcmp(name, "eglGetConfigs"))
		return (void *)eglGetConfigs;
	if (!strcmp(name, "eglChooseConfig"))
		return (void *)eglChooseConfig;
	if (!strcmp(name, "eglGetConfigAttrib"))
		return (void *)eglGetConfigAttrib;
	if (!strcmp(name, "eglBindAPI"))
		return (void *)eglBindAPI;
	if (!strcmp(name, "eglQueryAPI"))
		return (void *)eglQueryAPI;
	if (!strcmp(name, "eglCreateContext"))
		return (void *)guest_egl_create_context;
	if (!strcmp(name, "eglDestroyContext"))
		return (void *)guest_egl_destroy_context;
	if (!strcmp(name, "eglMakeCurrent"))
		return (void *)guest_egl_make_current;
	if (!strcmp(name, "eglGetCurrentContext"))
		return (void *)eglGetCurrentContext;
	if (!strcmp(name, "eglGetCurrentDisplay"))
		return (void *)eglGetCurrentDisplay;
	if (!strcmp(name, "eglGetCurrentSurface"))
		return (void *)eglGetCurrentSurface;
	if (!strcmp(name, "eglQueryContext"))
		return (void *)eglQueryContext;
	if (!strcmp(name, "eglCreatePbufferSurface"))
		return (void *)guest_egl_create_pbuffer_surface;
	if (!strcmp(name, "eglDestroySurface"))
		return (void *)guest_egl_destroy_surface;
	if (!strcmp(name, "eglQuerySurface"))
		return (void *)eglQuerySurface;
	if (!strcmp(name, "eglCreateSync"))
		return (void *)guest_egl_create_sync;
	if (!strcmp(name, "eglDestroySync"))
		return (void *)guest_egl_destroy_sync;
	if (!strcmp(name, "eglCreateSyncKHR"))
		return (void *)guest_egl_create_sync_khr;
	if (!strcmp(name, "eglCreateSync64KHR"))
		return (void *)guest_egl_create_sync64_khr;
	if (!strcmp(name, "eglDestroySyncKHR"))
		return (void *)guest_egl_destroy_sync_khr;
	if (!strcmp(name, "eglClientWaitSync"))
		return (void *)eglClientWaitSync;
	if (!strcmp(name, "eglWaitSync"))
		return (void *)eglWaitSync;
	if (!strcmp(name, "eglGetSyncAttrib"))
		return (void *)eglGetSyncAttrib;
	if (!strcmp(name, "eglWaitGL"))
		return (void *)eglWaitGL;
	if (!strcmp(name, "eglWaitNative"))
		return (void *)eglWaitNative;
	if (!strcmp(name, "eglWaitClient"))
		return (void *)eglWaitClient;
	if (!strcmp(name, "eglReleaseThread"))
		return (void *)eglReleaseThread;
	if (!strncmp(name, "gl", 2) || !strncmp(name, "egl", 3))
		return (void *)guest_egl_get_proc_address(name);
#endif
	if (!strncmp(name, "vk", 2))
		return (void *)guest_instance_proc(VK_NULL_HANDLE, name);
	return NULL;
}

#ifdef NX2_WITH_OUNCEVK_GL
/* ---- the screen through OunceVK (nx2gpu.h) ----
 * On Switch 2 OunceVK-GL: default
 * EGL display, RGBA8 ES3 window config on nwindowGetDefault(), ES 3 context,
 * swap interval 1. The program's CPU-drawn frame (terminal, graphical
 * session with its overlays) is uploaded to one texture and drawn as one
 * quad. The guest's GPU contexts share the display (nx2gpu_egl_acquire). */
static struct {
	int open, w, h, swap_errors;
	volatile int busy;
	unsigned long long frames;
	EGLSurface surf;
	EGLContext ctx;
	GLuint prog, tex, vbo;
	uint32_t *pixels;
} scr = { .surf = EGL_NO_SURFACE, .ctx = EGL_NO_CONTEXT };

static GLuint scr_shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	if (!s)
		return 0;
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[200] = "";
		glGetShaderInfoLog(s, (GLsizei)sizeof(log), NULL, log);
		NX2_LOGW(GFX, 16323, "screen: %s shader: %.180s", type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static void scr_teardown(EGLDisplay d)
{
	if (scr.ctx != EGL_NO_CONTEXT && scr.surf != EGL_NO_SURFACE && eglMakeCurrent(d, scr.surf, scr.surf, scr.ctx)) {
		if (scr.tex)
			glDeleteTextures(1, &scr.tex);
		if (scr.vbo)
			glDeleteBuffers(1, &scr.vbo);
		if (scr.prog)
			glDeleteProgram(scr.prog);
	}
	eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (scr.ctx != EGL_NO_CONTEXT)
		eglDestroyContext(d, scr.ctx);
	if (scr.surf != EGL_NO_SURFACE)
		eglDestroySurface(d, scr.surf);
	scr.ctx = EGL_NO_CONTEXT;
	scr.surf = EGL_NO_SURFACE;
	scr.tex = scr.vbo = scr.prog = 0;
	free(scr.pixels);
	scr.pixels = NULL;
}

int nx2h_gpu_present_open(int w, int h)
{
	if (scr.open)
		return 0;
	if (!gpu_ready && nx2h_gpu_init())
		return -1;
	/* Firefox Ounce refuses EGL on compact hosts (Civ VII: 2 MiB kernel
	 * resource; the NVK swapchain ran out there). */
	if (nx2h_info()->sysres_total < (8ULL << 20)) {
		NX2_LOGI(GFX, 16320, "screen stays on the CPU framebuffer: kernel resource %llu KiB",
			 (unsigned long long)(nx2h_info()->sysres_total >> 10));
		return -1;
	}
	uint64_t t0 = nx2h_monotonic_ns();
	NX2_OP(GFX, 16310, "T239 EGL initialization on the main thread (framebuffer closed)");
	PFNEGLDEBUGMESSAGECONTROLKHRPROC debug =
		(PFNEGLDEBUGMESSAGECONTROLKHRPROC)eglGetProcAddress("eglDebugMessageControlKHR");
	if (debug)
		debug(gpu_debug, NULL);
	__atomic_store_n(&gpu_opening, 1, __ATOMIC_RELAXED);
	EGLDisplay d = (EGLDisplay)nx2gpu_egl_acquire(NULL, NULL);
	__atomic_store_n(&gpu_opening, 0, __ATOMIC_RELAXED);
	if (!d) {
		if (debug)
			debug(NULL, NULL);
		eglReleaseThread();
		return -1;
	}
	cached_info.flags |= NX2_GPU_FLAG_EGL_GLES;
	const char *step = "nwindowSetDimensions";
	NWindow *win = nwindowGetDefault();
	Result wr = nwindowSetDimensions(win, (u32)w, (u32)h);
	if (R_FAILED(wr))
		NX2_LOGW(GFX, 16322, "screen: nwindowSetDimensions(%d, %d) rc=%#x", w, h, wr);
	eglBindAPI(EGL_OPENGL_ES_API);
	static const EGLint cfg_attr[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
					   EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
					   EGL_DEPTH_SIZE, 0, EGL_NONE };
	static const EGLint ctx_attr[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
	static const char vs[] =
		"#version 300 es\n"
		"layout(location = 0) in vec2 p;\n"
		"out vec2 uv;\n"
		"void main() { uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); gl_Position = vec4(p, 0.0, 1.0); }\n";
	static const char fs[] =
		"#version 300 es\n"
		"precision mediump float;\n"
		"in vec2 uv;\n"
		"uniform sampler2D t;\n"
		"out vec4 c;\n"
		"void main() { c = vec4(texture(t, uv).rgb, 1.0); }\n";
	static const GLfloat quad[] = { -1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f };
	EGLConfig cfg;
	EGLint n = 0;
	GLint linked = 0;
	step = "eglChooseConfig";
	if (!eglChooseConfig(d, cfg_attr, &cfg, 1, &n) || n < 1)
		goto fail;
	step = "eglCreateWindowSurface";
	scr.surf = eglCreateWindowSurface(d, cfg, win, NULL);
	if (scr.surf == EGL_NO_SURFACE)
		goto fail;
	step = "eglCreateContext";
	scr.ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
	if (scr.ctx == EGL_NO_CONTEXT)
		goto fail;
	step = "eglMakeCurrent";
	if (!eglMakeCurrent(d, scr.surf, scr.surf, scr.ctx))
		goto fail;
	eglSwapInterval(d, 1);
	step = "shaders";
	GLuint v = scr_shader(GL_VERTEX_SHADER, vs), f = scr_shader(GL_FRAGMENT_SHADER, fs);
	if (v && f && (scr.prog = glCreateProgram())) {
		glAttachShader(scr.prog, v);
		glAttachShader(scr.prog, f);
		glLinkProgram(scr.prog);
		glGetProgramiv(scr.prog, GL_LINK_STATUS, &linked);
	}
	if (v)
		glDeleteShader(v);
	if (f)
		glDeleteShader(f);
	if (!linked)
		goto fail;
	glUseProgram(scr.prog);
	glUniform1i(glGetUniformLocation(scr.prog, "t"), 0);
	glGenBuffers(1, &scr.vbo);
	glBindBuffer(GL_ARRAY_BUFFER, scr.vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glGenTextures(1, &scr.tex);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, scr.tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glViewport(0, 0, w, h);
	glDisable(GL_BLEND);
	step = "GL setup";
	if (glGetError() != GL_NO_ERROR)
		goto fail;
	step = "pixels";
	scr.pixels = calloc((size_t)w * (size_t)h, 4);
	if (!scr.pixels)
		goto fail;
	if (debug)
		debug(NULL, NULL);
	scr.w = w;
	scr.h = h;
	scr.frames = 0;
	scr.swap_errors = 0;
	scr.open = 1;
	const char *ren = (const char *)glGetString(GL_RENDERER);
	NX2_LOGI(GFX, 16321, "screen on OunceVK EGL %dx%d in %.1f ms (renderer %s)", w, h,
		 (nx2h_monotonic_ns() - t0) / 1e6, ren ? ren : "?");
	return 0;
fail:
	NX2_LOGW(GFX, 16322, "screen: %s failed (EGL %#x, GL %#x)", step, (unsigned)eglGetError(), (unsigned)glGetError());
	if (debug)
		debug(NULL, NULL);
	scr_teardown(d);
	nx2gpu_egl_release();
	return -1;
}

uint32_t *nx2h_gpu_present_pixels(void)
{
	return scr.open ? scr.pixels : NULL;
}

int nx2h_gpu_present(void)
{
	if (!scr.open)
		return -1;
	EGLDisplay d = host_egl_dpy;
	scr.busy = 1;   /* stays set if the thread is torn out of here */
	if (eglGetCurrentContext() != scr.ctx && !eglMakeCurrent(d, scr.surf, scr.surf, scr.ctx)) {
		scr.busy = 0;
		if (scr.swap_errors++ < 5)
			NX2_LOGW(GFX, 16324, "screen: eglMakeCurrent failed (%#x)", (unsigned)eglGetError());
		return -1;
	}
	glBindTexture(GL_TEXTURE_2D, scr.tex);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, scr.w, scr.h, GL_RGBA, GL_UNSIGNED_BYTE, scr.pixels);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	EGLBoolean swapped = eglSwapBuffers(d, scr.surf);
	scr.busy = 0;
	if (!swapped) {
		if (scr.swap_errors++ < 5)
			NX2_LOGW(GFX, 16324, "screen: eglSwapBuffers failed (%#x)", (unsigned)eglGetError());
		return -1;
	}
	if (++scr.frames == 1)
		NX2_LOGI(GFX, 16325, "screen: first frame presented through OunceVK");
	return 0;
}

int nx2h_gpu_present_busy(void) { return scr.busy; }

void nx2h_gpu_present_close(void)
{
	if (!scr.open)
		return;
	scr_teardown(host_egl_dpy);
	scr.open = 0;
	nx2gpu_egl_release();
	NX2_LOGI(GFX, 16326, "screen: OunceVK surface closed after %llu frames (display stays until shutdown)", scr.frames);
}
#else
int nx2h_gpu_present_open(int w, int h) { (void)w; (void)h; return -1; }
uint32_t *nx2h_gpu_present_pixels(void) { return NULL; }
int nx2h_gpu_present(void) { return -1; }
int nx2h_gpu_present_busy(void) { return 0; }
void nx2h_gpu_present_close(void) {}
#endif

#else /* !NX2_WITH_OUNCEVK */

int nx2h_gpu_present_open(int w, int h) { (void)w; (void)h; return -1; }
uint32_t *nx2h_gpu_present_pixels(void) { return NULL; }
int nx2h_gpu_present(void) { return -1; }
int nx2h_gpu_present_busy(void) { return 0; }
void nx2h_gpu_present_close(void) {}
int nx2h_gpu_init(void) { return -1; }
void nx2h_gpu_fini(void) {}
void nx2h_gpu_thread_fini(void) {}
void nx2h_gpu_info(struct nx2_gpu_info *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	out->abi_version = NX2_GPU_ABI_VERSION;
	snprintf(out->backend, sizeof(out->backend), "none");
	snprintf(out->device_name, sizeof(out->device_name), "OunceVK not linked (software fallback)");
}
void *nx2h_gpu_symbol(const char *name) { (void)name; return NULL; }

#endif
