/* SPDX-License-Identifier: GPL-2.0-or-later
 * kwinprobe - guest program (Arch Linux ARM, aarch64): checks the exact
 * conditions KWin 6.8's DRM backend waits for before it presents a frame,
 * on NX2PC's KMS device, one line per finding:
 *   - clocks: the program's CLOCK_MONOTONIC against the kernel's (page-flip
 *     event timestamp, /proc/uptime) and an absolute timerfd
 *   - buffer readiness: poll(POLLIN, 0) on a GBM buffer's dma-buf and on the
 *     sync_file DMA_BUF_IOCTL_EXPORT_SYNC_FILE makes of it
 *     (DrmAtomicCommit::isReadyFor -> DrmFramebuffer::isReadable)
 *   - EGL fence extensions (EGL_ANDROID_native_fence_sync)
 *   - one atomic commit with a page-flip event
 *   kwinprobe [/dev/dri/card0]
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/timerfd.h>
#include <linux/dma-buf.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>

static int64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void poll_report(const char *what, int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int64_t t0 = mono_ns();
	int r = poll(&p, 1, 0);
	int e = errno;
	printf("kwinprobe: %s: poll(POLLIN,0) = %d revents %#x (%s) in %.2f ms -> %s\n", what, r, p.revents,
	       r < 0 ? strerror(e) : "ok", (mono_ns() - t0) / 1e6,
	       r > 0 && (p.revents & (POLLIN | POLLNVAL)) ? "KWin: readable" : "KWin: NOT readable (commit waits)");
}

static int64_t flip_ts;
static void flip_done(int fd, unsigned seq, unsigned s, unsigned us, unsigned crtc, void *data)
{
	flip_ts = (int64_t)s * 1000000000LL + (int64_t)us * 1000;
	*(int *)data = 0;
}

static uint32_t prop_id(int fd, uint32_t obj, uint32_t type, const char *name)
{
	drmModeObjectProperties *pr = drmModeObjectGetProperties(fd, obj, type);
	uint32_t id = 0;
	for (uint32_t i = 0; pr && i < pr->count_props && !id; i++) {
		drmModePropertyRes *p = drmModeGetProperty(fd, pr->props[i]);
		if (p && !strcmp(p->name, name))
			id = p->prop_id;
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(pr);
	return id;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/dri/card0";
	setvbuf(stdout, NULL, _IOLBF, 0);

	/* 1. clocks */
	FILE *u = fopen("/proc/uptime", "r");
	double up = 0;
	if (u) {
		if (fscanf(u, "%lf", &up) != 1)
			up = 0;
		fclose(u);
	}
	int64_t m = mono_ns();
	printf("kwinprobe: clock: CLOCK_MONOTONIC %.3f s, kernel /proc/uptime %.2f s, difference %.3f s\n", m / 1e9, up,
	       m / 1e9 - up);
	int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
	struct itimerspec its = { 0 };
	int64_t due = mono_ns() + 100000000LL;
	its.it_value.tv_sec = due / 1000000000LL;
	its.it_value.tv_nsec = due % 1000000000LL;
	int tr = timerfd_settime(tfd, TFD_TIMER_ABSTIME, &its, NULL);
	struct pollfd tp = { .fd = tfd, .events = POLLIN };
	int64_t t0 = mono_ns();
	int pr = poll(&tp, 1, 1500);
	printf("kwinprobe: clock: timerfd ABSTIME now+100 ms: settime %d, %s after %.0f ms\n", tr,
	       pr > 0 ? "fired" : "NOT fired", (mono_ns() - t0) / 1e6);
	close(tfd);

	/* 2. KMS + GBM buffer */
	int fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		printf("kwinprobe: open %s: %s\n", dev, strerror(errno));
		return 1;
	}
	uint64_t cap = 0;
	drmGetCap(fd, DRM_CAP_SYNCOBJ, &cap);
	printf("kwinprobe: DRM_CAP_SYNCOBJ %" PRIu64 ",", cap);
	cap = 0;
	drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap);
	printf(" TIMELINE %" PRIu64 ",", cap);
	cap = 0;
	drmGetCap(fd, DRM_CAP_PRIME, &cap);
	printf(" PRIME %#" PRIx64 ",", cap);
	cap = 0;
	drmGetCap(fd, DRM_CAP_TIMESTAMP_MONOTONIC, &cap);
	printf(" TIMESTAMP_MONOTONIC %" PRIu64 ",", cap);
	cap = 0;
	drmGetCap(fd, DRM_CAP_CRTC_IN_VBLANK_EVENT, &cap);
	printf(" CRTC_IN_VBLANK_EVENT %" PRIu64 ",", cap);
	cap = 0;
	drmGetCap(fd, DRM_CAP_ADDFB2_MODIFIERS, &cap);
	printf(" ADDFB2_MODIFIERS %" PRIu64 "\n", cap);
	struct gbm_device *gbm = gbm_create_device(fd);
	struct gbm_bo *bo = gbm ? gbm_bo_create(gbm, 1280, 720, GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING)
				: NULL;
	printf("kwinprobe: gbm %s, buffer %s\n", gbm ? gbm_device_get_backend_name(gbm) : "-", bo ? "ok" : strerror(errno));
	if (!bo)
		return 1;
	int dfd = gbm_bo_get_fd(bo);
	printf("kwinprobe: dma-buf fd %d (%s)\n", dfd, dfd < 0 ? strerror(errno) : "ok");
	if (dfd >= 0) {
		poll_report("dma-buf", dfd);
		struct dma_buf_export_sync_file req = { .flags = DMA_BUF_SYNC_READ, .fd = -1 };
		int r = ioctl(dfd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &req);
		printf("kwinprobe: DMA_BUF_IOCTL_EXPORT_SYNC_FILE = %d (%s), sync fd %d\n", r, r ? strerror(errno) : "ok",
		       req.fd);
		if (!r && req.fd >= 0)
			poll_report("sync_file", req.fd);
	}

	/* 3. EGL fence extensions */
	PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = gpd ? gpd(EGL_PLATFORM_GBM_KHR, gbm, NULL) : EGL_NO_DISPLAY;
	EGLint maj = 0, min = 0;
	if (dpy != EGL_NO_DISPLAY && eglInitialize(dpy, &maj, &min)) {
		const char *ext = eglQueryString(dpy, EGL_EXTENSIONS);
		printf("kwinprobe: EGL %d.%d: native_fence_sync %s, KHR_fence_sync %s, KHR_wait_sync %s\n", maj, min,
		       ext && strstr(ext, "EGL_ANDROID_native_fence_sync") ? "yes" : "no",
		       ext && strstr(ext, "EGL_KHR_fence_sync") ? "yes" : "no",
		       ext && strstr(ext, "EGL_KHR_wait_sync") ? "yes" : "no");
	} else {
		printf("kwinprobe: EGL not initialised\n");
	}

	/* 4. one atomic commit with a page-flip event (as KWin's first frame) */
	drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
	int atomic = !drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1);
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *con = res ? drmModeGetConnector(fd, res->connectors[0]) : NULL;
	drmModePlaneRes *pl = drmModeGetPlaneResources(fd);
	if (!atomic || !con || !con->count_modes || !pl) {
		printf("kwinprobe: no atomic KMS (atomic %d)\n", atomic);
		return 1;
	}
	uint32_t crtc = res->crtcs[0], plane = 0;
	for (uint32_t i = 0; i < pl->count_planes && !plane; i++) {
		drmModePlane *p = drmModeGetPlane(fd, pl->planes[i]);
		uint32_t t = prop_id(fd, p->plane_id, DRM_MODE_OBJECT_PLANE, "type");
		drmModeObjectProperties *op = drmModeObjectGetProperties(fd, p->plane_id, DRM_MODE_OBJECT_PLANE);
		for (uint32_t k = 0; op && k < op->count_props; k++)
			if (op->props[k] == t && op->prop_values[k] == DRM_PLANE_TYPE_PRIMARY)
				plane = p->plane_id;
		drmModeFreeObjectProperties(op);
		drmModeFreePlane(p);
	}
	uint32_t fb = 0, h[4] = { gbm_bo_get_handle(bo).u32 }, pi[4] = { gbm_bo_get_stride(bo) }, of[4] = { 0 };
	if (drmModeAddFB2(fd, 1280, 720, GBM_FORMAT_XRGB8888, h, pi, of, &fb, 0)) {
		printf("kwinprobe: AddFB2: %s\n", strerror(errno));
		return 1;
	}
	uint32_t blob = 0;
	drmModeCreatePropertyBlob(fd, &con->modes[0], sizeof(con->modes[0]), &blob);
	drmModeAtomicReq *rq = drmModeAtomicAlloc();
	drmModeAtomicAddProperty(rq, con->connector_id, prop_id(fd, con->connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID"), crtc);
	drmModeAtomicAddProperty(rq, crtc, prop_id(fd, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID"), blob);
	drmModeAtomicAddProperty(rq, crtc, prop_id(fd, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE"), 1);
	const char *pn[] = { "FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H" };
	uint64_t pv[] = { fb, crtc, 0, 0, 1280ULL << 16, 720ULL << 16, 0, 0, 1280, 720 };
	for (int i = 0; i < 10; i++)
		drmModeAtomicAddProperty(rq, plane, prop_id(fd, plane, DRM_MODE_OBJECT_PLANE, pn[i]), pv[i]);
	int r = drmModeAtomicCommit(fd, rq, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
	printf("kwinprobe: atomic TEST|ALLOW_MODESET = %d (%s)\n", r, r ? strerror(errno) : "ok");
	int waiting = 1;
	int64_t c0 = mono_ns();
	r = drmModeAtomicCommit(fd, rq, DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_ALLOW_MODESET, &waiting);
	printf("kwinprobe: atomic commit (modeset + flip event) = %d (%s)\n", r, r ? strerror(errno) : "ok");
	drmEventContext ev = { .version = 3, .page_flip_handler2 = flip_done };
	while (!r && waiting) {
		struct pollfd p = { fd, POLLIN, 0 };
		if (poll(&p, 1, 3000) <= 0) {
			printf("kwinprobe: no page-flip event within 3 s\n");
			break;
		}
		drmHandleEvent(fd, &ev);
	}
	if (!waiting) {
		int64_t now = mono_ns();
		printf("kwinprobe: flip event after %.1f ms; event timestamp %.3f s, CLOCK_MONOTONIC %.3f s -> %s by %.3f s\n",
		       (now - c0) / 1e6, flip_ts / 1e9, now / 1e9,
		       flip_ts > now ? "timestamp in the FUTURE" : "timestamp in the past", (now - flip_ts) / 1e9);
	}
	/* the buffer after it was scanned out (KWin checks readiness of every new frame) */
	if (dfd >= 0)
		poll_report("dma-buf after commit", dfd);
	return 0;
}
