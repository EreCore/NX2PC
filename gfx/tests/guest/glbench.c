/* SPDX-License-Identifier: GPL-2.0-or-later
 * glbench - KMS/GBM/EGL/GLES2 textured alpha-blended compositor benchmark
 * mimicking KWin's full-screen desktop compositing workload (multiple layered
 * 1280x720 textured quads with shaders). Prints pure render FPS and frame ms.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static GLuint make_shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		fprintf(stderr, "shader err: %s\n", log);
		return 0;
	}
	return s;
}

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

static void flip_done(int fd, unsigned seq, unsigned s, unsigned us, void *data) { (void)fd; (void)seq; (void)s; (void)us; *(int *)data = 0; }

int main(int argc, char **argv)
{
	int frames = argc > 1 ? atoi(argv[1]) : 40;
	int layers = argc > 2 ? atoi(argv[2]) : 4;
	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror("open card0"); return 1; }
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *con = drmModeGetConnector(fd, res->connectors[0]);
	drmModeModeInfo mode = con->modes[0];
	uint32_t crtc = res->crtcs[0];

	struct gbm_device *gbm = gbm_create_device(fd);
	struct gbm_surface *gs = gbm_surface_create(gbm, mode.hdisplay, mode.vdisplay, GBM_FORMAT_XRGB8888,
						    GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = gpd ? gpd(EGL_PLATFORM_GBM_KHR, gbm, NULL) : eglGetDisplay((EGLNativeDisplayType)gbm);
	EGLint maj = 0, min = 0;
	if (!dpy || !eglInitialize(dpy, &maj, &min)) { fprintf(stderr, "eglInitialize failed\n"); return 1; }
	eglBindAPI(EGL_OPENGL_ES_API);
	EGLint ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
	EGLConfig cfgs[64], cfg = NULL;
	EGLint n = 0;
	eglChooseConfig(dpy, ca, cfgs, 64, &n);
	for (int i = 0; i < n; i++) {
		EGLint id = 0;
		eglGetConfigAttrib(dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &id);
		if (id == GBM_FORMAT_XRGB8888) { cfg = cfgs[i]; break; }
	}
	EGLint cta[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, cta);
	EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
	if (!ctx || !surf || !eglMakeCurrent(dpy, surf, surf, ctx)) { fprintf(stderr, "eglMakeCurrent failed\n"); return 1; }
	printf("glbench: renderer=%s | version=%s | %dx%d layers=%d frames=%d\n",
	       glGetString(GL_RENDERER), glGetString(GL_VERSION), mode.hdisplay, mode.vdisplay, layers, frames);
	fflush(stdout);

	const char *vs_src =
		"attribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv;\n"
		"uniform vec2 u_off; uniform vec2 u_scale;\n"
		"void main(){ v_uv = a_uv; gl_Position = vec4(a_pos * u_scale + u_off, 0.0, 1.0); }\n";
	const char *fs_src =
		"precision mediump float; varying vec2 v_uv; uniform sampler2D u_tex; uniform float u_alpha;\n"
		"void main(){ vec4 c = texture2D(u_tex, v_uv); gl_FragColor = vec4(c.rgb, c.a * u_alpha); }\n";
	GLuint prog = glCreateProgram();
	glAttachShader(prog, make_shader(GL_VERTEX_SHADER, vs_src));
	glAttachShader(prog, make_shader(GL_FRAGMENT_SHADER, fs_src));
	glBindAttribLocation(prog, 0, "a_pos");
	glBindAttribLocation(prog, 1, "a_uv");
	glLinkProgram(prog);
	glUseProgram(prog);

	/* 512x512 RGBA test texture */
	unsigned char *tex = malloc(512 * 512 * 4);
	for (int y = 0; y < 512; y++)
		for (int x = 0; x < 512; x++) {
			size_t i = ((size_t)y * 512 + x) * 4;
			tex[i + 0] = (unsigned char)((x * 255) / 511);
			tex[i + 1] = (unsigned char)((y * 255) / 511);
			tex[i + 2] = (unsigned char)(((x ^ y) * 255) / 511);
			tex[i + 3] = 220;
		}
	GLuint tid = 0;
	glGenTextures(1, &tid);
	glBindTexture(GL_TEXTURE_2D, tid);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 512, 512, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
	free(tex);

	static const float quad[] = {
		-1.f, -1.f, 0.f, 0.f,
		 1.f, -1.f, 1.f, 0.f,
		-1.f,  1.f, 0.f, 1.f,
		 1.f,  1.f, 1.f, 1.f,
	};
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), quad);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), quad + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glViewport(0, 0, mode.hdisplay, mode.vdisplay);

	GLint u_off = glGetUniformLocation(prog, "u_off");
	GLint u_scale = glGetUniformLocation(prog, "u_scale");
	GLint u_alpha = glGetUniformLocation(prog, "u_alpha");
	glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);

	/* Warmup 2 frames (shader compilation / JIT) */
	struct gbm_bo *prev = NULL;
	uint64_t t_warm0 = mono_ns();
	uint64_t t_start = 0;
	for (int f = -2; f < frames; f++) {
		if (f == 0)
			t_start = mono_ns();
		glClearColor(0.08f, 0.10f, 0.14f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		for (int l = 0; l < layers; l++) {
			float phase = (float)(f + 2) * 0.08f + (float)l * 0.7f;
			float sc = l == 0 ? 1.0f : (0.65f - 0.08f * l);
			float ox = l == 0 ? 0.0f : 0.25f * sinf(phase);
			float oy = l == 0 ? 0.0f : 0.20f * cosf(phase);
			glUniform2f(u_off, ox, oy);
			glUniform2f(u_scale, sc, sc);
			glUniform1f(u_alpha, l == 0 ? 1.0f : 0.85f);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		}
		glFinish();
		eglSwapBuffers(dpy, surf);
		struct gbm_bo *bo = gbm_surface_lock_front_buffer(gs);
		uint32_t fbid = bo ? fb_of(fd, bo) : 0;
		if (f == -2) {
			drmModeSetCrtc(fd, crtc, fbid, 0, 0, &con->connector_id, 1, &mode);
		} else {
			int waiting = 1;
			if (!drmModePageFlip(fd, crtc, fbid, DRM_MODE_PAGE_FLIP_EVENT, &waiting)) {
				drmEventContext ev = { .version = 2, .page_flip_handler = flip_done };
				while (waiting) {
					struct pollfd p = { fd, POLLIN, 0 };
					if (poll(&p, 1, 2000) <= 0) break;
					drmHandleEvent(fd, &ev);
				}
			}
		}
		if (prev) gbm_surface_release_buffer(gs, prev);
		prev = bo;
	}
	uint64_t t_end = mono_ns();
	double warm_ms = (double)(t_start - t_warm0) / 1e6;
	double run_s = (double)(t_end - t_start) / 1e9;
	double fps = frames / (run_s > 1e-6 ? run_s : 1e-6);
	printf("glbench: warmup=%.1f ms | %d frames in %.3f s -> %.2f FPS (%.2f ms/frame)\n",
	       warm_ms, frames, run_s, fps, (run_s * 1000.0) / frames);
	fflush(stdout);
	if (prev) gbm_surface_release_buffer(gs, prev);
	return 0;
}
