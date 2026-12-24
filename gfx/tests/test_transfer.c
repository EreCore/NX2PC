/* SPDX-License-Identifier: GPL-2.0-or-later
 * Host-only, headless Mesa GLES 3. No console, KMS, guest or QEMU.
 * Replace just the AArch64 call gate. Exercise the real bridge with
 * asymmetric rows and an intentionally hostile caller state.
 */
#define NX2_GL_HOST_TEST
#include "../guest/libglesv2_nx2.c"
#include <EGL/egl.h>
#include <assert.h>

static void *resolve_wrapped_locked(const char *name)
{
	void *p = (void *)eglGetProcAddress(name);
	assert(p);
	return p;
}

static void *resolve_optional_locked(const char *name)
{
	return (void *)eglGetProcAddress(name);
}

static unsigned releases;
static void release_map(struct nx2_dmabuf *map)
{
	++releases;
}

static struct nx2_egl_image *publish(uint32_t *buffer)
{
	struct nx2_egl_image *image = calloc(1, sizeof(*image));
	assert(image);
	*image = (struct nx2_egl_image){
		.magic = NX2_EGL_IMG_MAGIC, .vaddr = buffer + 1, .offset = 4,
		.width = 3, .height = 2, .pitch = 20, .fourcc = 0x34325241,
		.release = release_map
	};
	nx2_gl_publish_image(image);
	return image;
}

static void check_state(GLuint read, GLuint draw, GLuint pack, GLuint unpack)
{
	assert(binding(GL_READ_FRAMEBUFFER_BINDING) == read);
	assert(binding(GL_FRAMEBUFFER_BINDING) == draw);
	assert(binding(GL_PIXEL_PACK_BUFFER_BINDING) == pack);
	assert(binding(GL_PIXEL_UNPACK_BUFFER_BINDING) == unpack);
	assert(binding(GL_SCISSOR_TEST) == 1);
	GLint rect[4];
	p_glGetIntegerv(GL_VIEWPORT, rect);
	assert(rect[0] == 3 && rect[1] == 2 && rect[2] == 1 && rect[3] == 7);
	p_glGetIntegerv(GL_SCISSOR_BOX, rect);
	assert(rect[0] == 1 && rect[1] == 0 && rect[2] == 1 && rect[3] == 1);
	for (int i = 0; i < 10; ++i)
		assert(binding(pixel_keys[i]) == (GLuint)(i < 2 ? 8 : i + 5));
	assert(glGetError() == GL_NO_ERROR);
}

/* A window surface as libEGL keeps it: new size at the next frame only. */
static struct window {
	struct nx2_gl_frame frame;
	GLuint fbo, color, depth;
	unsigned w, h, want_w, want_h, resized;
} win;

static void begin_window(struct nx2_gl_frame *f)
{
	assert(f == &win.frame);
	if (win.want_w != win.w || win.want_h != win.h) {
		assert(!nx2_gl_resize_backing_fbo(win.fbo, win.color, win.depth, win.want_w, win.want_h));
		win.w = win.want_w;
		win.h = win.want_h;
		++win.resized;
	}
}

static void check_window(uint32_t want)
{
	static uint32_t px[64 * 64];
	memset(px, 0x5a, sizeof(px));
	assert(!nx2_gl_readback_fbo(win.fbo, win.w, win.h, px, 64 * 4, 1, 1));
	for (unsigned y = 0; y < win.h; y++)
		for (unsigned x = 0; x < 64; x++)
			assert(px[y * 64 + x] == (x < win.w ? want : 0x5a5a5a5a));
}

static void test_window(void)
{
	p_glDisable(GL_SCISSOR_TEST);
	win.frame.begin = begin_window;
	win.w = win.want_w = 24;
	win.h = win.want_h = 9;
	win.fbo = nx2_gl_create_backing_fbo(win.w, win.h, &win.color, &win.depth);
	assert(win.fbo);
	check_window(0);                        /* never foreign memory */
	nx2_gl_set_default_fbo(win.fbo, win.w, win.h);
	nx2_gl_set_frame(&win.frame);
	const GLfloat blue[] = {0, 0, 1, 1}, red[] = {1, 0, 0, 1};
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glClearBufferfv(GL_COLOR, 0, blue);
	assert(win.frame.started && !win.resized);
	/* The window grows while the picture is drawn: the picture stays. */
	win.want_w = 40;
	win.want_h = 33;
	glClearBufferfv(GL_COLOR, 0, blue);
	assert(!win.resized);
	check_window(0xff0000ff);
	/* eglSwapBuffers ends the frame. The next draw has the new size. */
	win.frame.started = 0;
	p_glColorMask(0, 1, 0, 1);
	p_glClearColor(0.5f, 0.25f, 1, 1);
	glClear(GL_DEPTH_STENCIL_ATTACHMENT & 0);   /* no colour: not a draw */
	assert(!win.frame.started);
	p_glColorMask(1, 1, 1, 1);
	glClearBufferfv(GL_COLOR, 0, red);
	assert(win.resized == 1 && win.w == 40 && win.h == 33);
	check_window(0xffff0000);
	/* Storage that was only reallocated reads as empty, state survives. */
	p_glColorMask(0, 1, 0, 1);
	assert(!nx2_gl_resize_backing_fbo(win.fbo, win.color, win.depth, 17, 5));
	win.w = 17;
	win.h = 5;
	check_window(0);
	GLboolean mask[4];
	GLfloat color[4];
	p_glGetBooleanv(GL_COLOR_WRITEMASK, mask);
	p_glGetFloatv(GL_COLOR_CLEAR_VALUE, color);
	assert(!mask[0] && mask[1] && !mask[2] && mask[3]);
	assert(color[0] == 0.5f && color[1] == 0.25f && color[2] == 1 && color[3] == 1);
	p_glColorMask(1, 1, 1, 1);
	nx2_gl_set_frame(NULL);
	nx2_gl_set_default_fbo(0, 0, 0);
	assert(draw_wrapper("glDrawElementsBaseVertex") == (void *)glDrawElementsBaseVertex);
	assert(draw_wrapper("glDrawElementsBaseVertexEXT") == (void *)glDrawElementsBaseVertex);
	assert(!draw_wrapper("glDrawElementsBaseVertexFoo") && !draw_wrapper("glDrawElements"));
	assert(glGetError() == GL_NO_ERROR);
}

/* The window's parts by the names that OpenGL has for them, in a new context
 * of any kind. An object of the program's own keeps the names it has. */
static void test_names(EGLDisplay dpy, EGLenum api, const EGLint *attr, const char *what)
{
	const int desktop = api == EGL_OPENGL_API;
	assert(eglBindAPI(api));
	EGLContext c = eglCreateContext(dpy, NULL, NULL, attr);
	assert(c && eglMakeCurrent(dpy, NULL, NULL, c));
	assert(!nx2_gl_register_context(c, NULL));
	nx2_gl_current_context(c);
	assert(glGetError() == GL_NO_ERROR);   /* nothing of ours for the program to find */
	printf("%s: %s\n", what, p_glGetString(GL_VERSION));
	GLuint color, depth, own, tex;
	GLuint window = nx2_gl_create_backing_fbo(20, 10, &color, &depth);
	assert(window);
	nx2_gl_set_default_fbo(window, 20, 10);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	const GLenum back[] = { GL_BACK }, parts[] = { GL_COLOR, GL_DEPTH, GL_STENCIL };
	glDrawBuffers(1, back);
	glReadBuffer(GL_BACK);
	if (desktop) {
		glDrawBuffer_window(GL_BACK_LEFT);
		glReadBuffer(GL_FRONT);
	}
	assert(glGetError() == GL_NO_ERROR);
	GLint v = -1;
	glGetIntegerv(GL_DRAW_BUFFER0, &v);
	assert(v == GL_BACK);
	glGetIntegerv(GL_READ_BUFFER, &v);
	assert(v == GL_BACK);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &v);
	assert(v == 0);
	const struct { GLenum part, name; GLint want; } ask[] = {
		{ GL_BACK, 0x8212 /* RED_SIZE */, 8 }, { GL_BACK, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, GL_FRAMEBUFFER_DEFAULT },
		{ GL_DEPTH, 0x8216 /* DEPTH_SIZE */, 24 }, { GL_STENCIL, 0x8217 /* STENCIL_SIZE */, 8 },
		{ GL_BACK_LEFT, 0x8215 /* ALPHA_SIZE */, 8 },
	};
	for (unsigned i = 0; i < sizeof(ask) / sizeof(*ask); i++) {
		v = -1;
		glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, ask[i].part, ask[i].name, &v);
		assert(v == ask[i].want);
	}
	const GLfloat green[] = {0, 1, 0, 1};
	p_glDisable(GL_SCISSOR_TEST);
	glClearBufferfv(GL_COLOR, 0, green);
	glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, parts + 1);
	uint32_t px = 0;
	p_glReadPixels(7, 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
	assert(px == 0xff00ff00 && glGetError() == GL_NO_ERROR);
	glInvalidateSubFramebuffer(GL_FRAMEBUFFER, 1, parts, 0, 0, 4, 4);
	p_glGenFramebuffers(1, &own);
	p_glGenTextures(1, &tex);
	p_glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glBindFramebuffer(GL_FRAMEBUFFER, own);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	glGetIntegerv(GL_READ_BUFFER, &v);
	assert(v == GL_COLOR_ATTACHMENT0 && glGetError() == GL_NO_ERROR);
	glReadBuffer(GL_BACK);
	assert(glGetError() != GL_NO_ERROR);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &own);
	glDeleteTextures(1, &tex);
	nx2_gl_set_default_fbo(0, 0, 0);
	nx2_gl_destroy_backing_fbo(window, color, depth);
	assert(glGetError() == GL_NO_ERROR);
	nx2_gl_destroy_context(c);
	nx2_gl_current_context(NULL);
	eglMakeCurrent(dpy, NULL, NULL, NULL);
	eglDestroyContext(dpy, c);
}

int main(void)
{
	EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	assert(eglInitialize(dpy, NULL, NULL));
	const EGLint attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, NULL, NULL, attr);
	assert(ctx && eglMakeCurrent(dpy, NULL, NULL, ctx));
	load_transfer_functions();
	assert(!nx2_gl_register_context(ctx, NULL));
	nx2_gl_current_context(ctx);
	printf("Host GLES: %s\n", p_glGetString(GL_RENDERER));
	GLuint fbo[2], tex[2], pbo[2], rb;
	void (*gen_buffers)(GLsizei, GLuint *) = resolve_wrapped_locked("glGenBuffers");
	gen_buffers(2, pbo);
	p_glGenFramebuffers(2, fbo);
	p_glGenTextures(2, tex);
	p_glGenRenderbuffers(1, &rb);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[0]);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[1]);
	p_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[0]);
	p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[1]);
	for (int i = 0; i < 10; ++i)
		p_glPixelStorei(pixel_keys[i], i < 2 ? 8 : i + 5);
	p_glEnable(GL_SCISSOR_TEST);
	p_glScissor(1, 0, 1, 1);
	p_glViewport(3, 2, 1, 7);
	const uint32_t original[] = {77, 0xff102030, 0xff405060, 0xff8090a0, 41, 42,
				     0xff012345, 0xff6789ab, 0xffcdef01};
	uint32_t a[9], b[9], flipped[6] = {0};
	memcpy(a, original, sizeof(a));
	memcpy(b, original, sizeof(b));
	GLuint color, depth;
	GLuint backing = nx2_gl_create_backing_fbo(4, 5, &color, &depth);
	assert(backing && !nx2_gl_resize_backing_fbo(backing, color, depth, 5, 6));
	nx2_gl_destroy_backing_fbo(backing, color, depth);
	assert(nx2_gl_readback_fbo(fbo[0], 3, 2, flipped, 12, 1, 1) == -1);
	check_state(fbo[0], fbo[1], pbo[0], pbo[1]);
	for (int n = 0; n < 2; ++n) {
		p_glBindTexture(GL_TEXTURE_2D, tex[n]);
		struct nx2_egl_image *image = publish(n ? b : a);
		glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
		assert(!nx2_gl_destroy_image(image));
		assert(!releases && binding(GL_TEXTURE_BINDING_2D) == tex[n]);
		check_state(fbo[0], fbo[1], pbo[0], pbo[1]);
	}
	glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[0], 0);
	p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[1]);
	p_glReadBuffer(0);
	p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[0]);
	assert(!nx2_gl_readback_fbo(fbo[1], 3, 2, flipped, 12, 1, 1));
	assert(!memcmp(flipped, original + 6, 12) && !memcmp(flipped + 3, original + 1, 12));
	check_state(fbo[0], fbo[1], pbo[0], pbo[1]);
	p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[1]);
	assert(binding(GL_READ_BUFFER) == 0);
	p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[0]);
	const GLfloat red[] = {1, 0, 0, 1}, green[] = {0, 1, 0, 1};
	glClearBufferfv(GL_COLOR, 0, red);
	glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[1], 0);
	assert(a[2] == 0xffff0000 && b[2] == original[2]);
	glClearBufferfv(GL_COLOR, 0, green);
	glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
	assert(b[2] == 0xff00ff00 && a[2] == 0xffff0000);
	for (int i = 0; i < 9; i++)
		if (i != 2)
			assert(a[i] == original[i] && b[i] == original[i]);
	p_glBindRenderbuffer(GL_RENDERBUFFER, rb);
	struct nx2_egl_image *image = publish(a);
	glEGLImageTargetRenderbufferStorageOES(GL_RENDERBUFFER, image);
	assert(!nx2_gl_destroy_image(image));
	glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	glClearBufferfv(GL_COLOR, 0, green);
	glFinish();
	assert(!memcmp(a, b, sizeof(a)));
	check_state(fbo[0], fbo[1], pbo[0], pbo[1]);
	glDeleteFramebuffers(2, fbo);
	glDeleteTextures(2, tex);
	glDeleteRenderbuffers(1, &rb);
	assert(releases == 3 && !images && !current->group->objects);
	test_window();
	/* A closed window in another context: names go with their owner. */
	struct nx2_gl_owner owner = nx2_gl_current_owner();
	assert(owner.context && owner.group);
	nx2_gl_current_context(NULL);
	nx2_gl_drop_backing(owner, win.fbo, win.color, win.depth);
	assert(contexts->garbage && contexts->group->garbage);
	nx2_gl_current_context(ctx);
	assert(!current->garbage && !current->group->garbage);
	GLboolean (*is_texture)(GLuint) = resolve_wrapped_locked("glIsTexture");
	GLboolean (*is_framebuffer)(GLuint) = resolve_wrapped_locked("glIsFramebuffer");
	assert(!is_texture(win.color) && !is_framebuffer(win.fbo));
	nx2_gl_drop_backing((struct nx2_gl_owner){ 9999, 9999 }, 1, 1, 1);   /* owner gone */
	assert(!current->garbage && !current->group->garbage);
	/* Over the former 128-object limit, plus independent and shared namespaces. */
	GLuint many[140];
	p_glGenTextures(140, many);
	for (int i = 0; i < 140; ++i) {
		p_glBindTexture(GL_TEXTURE_2D, many[i]);
		image = publish(a);
		glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
		assert(!nx2_gl_destroy_image(image));
	}
	assert(releases == 3 && glGetError() == GL_NO_ERROR);
	assert(!nx2_gl_register_context(&rb, NULL));
	assert(!nx2_gl_register_context(&color, ctx));
	nx2_gl_current_context(&rb);
	assert(!*object_link(0, many[0]));
	nx2_gl_destroy_context(&rb);
	nx2_gl_current_context(&color);
	assert(*object_link(0, many[139]));
	nx2_gl_destroy_context(&color);
	nx2_gl_current_context(ctx);
	nx2_gl_destroy_context(ctx);
	nx2_gl_current_context(NULL);
	assert(releases == 143 && !contexts && !images);
	eglMakeCurrent(dpy, NULL, NULL, NULL);
	eglDestroyContext(dpy, ctx);
	test_names(dpy, EGL_OPENGL_ES_API, attr, "OpenGL ES");
	const EGLint core[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_NONE }, old[] = { EGL_NONE };
	test_names(dpy, EGL_OPENGL_API, core, "OpenGL, core profile");
	test_names(dpy, EGL_OPENGL_API, old, "OpenGL, everything old");
	eglTerminate(dpy);
	puts("transfer OK");
	return 0;
}
