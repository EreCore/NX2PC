/* SPDX-License-Identifier: GPL-2.0-or-later
 * libGLESv2.so.2 - Guest OpenGL ES 2.0/3.2 + OpenGL bridge for NX2Linux.
 *
 * Routes GL draw calls directly into Switch 2's native OunceVK-GL (NVIDIA T239
 * Ampere) via precompiled W^X AArch64 nx2_hostcall stubs — zero libLLVM, zero
 * libgallium, zero IPC. Also handles:
 *   - Default FBO (0) redirection to virtual surface backing FBOs (Wayland/GBM)
 *   - EGL_LINUX_DMA_BUF_EXT (glEGLImageTargetTexture2DOES / Renderbuffer)
 *     syncing rendered T239 scanout FBOs back into nx2drm dumb buffers.
 */
#define _GNU_SOURCE
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nx2_gpu_bridge.h"
#include "buffer_bounds.h"

/* Minimal GL constants (avoid header version mismatches) */
#define GL_INVALID_OPERATION 0x0502
#define GL_INVALID_ENUM 0x0500
#define GL_OUT_OF_MEMORY 0x0505
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE 0x8CD0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME 0x8CD1
#define GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL 0x8CD2
#define GL_TEXTURE 0x1702
#define GL_COLOR 0x1800
#define GL_NEAREST 0x2600
#define GL_READ_BUFFER 0x0C02
#define GL_SCISSOR_TEST 0x0C11
#define GL_SCISSOR_BOX 0x0C10
#define GL_VIEWPORT 0x0BA2
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#define GL_PIXEL_UNPACK_BUFFER_BINDING 0x88EF
#define GL_UNPACK_SKIP_ROWS 0x0CF3
#define GL_UNPACK_SKIP_PIXELS 0x0CF4
#define GL_UNPACK_IMAGE_HEIGHT 0x806E
#define GL_UNPACK_SKIP_IMAGES 0x806D
#define GL_PACK_REVERSE_ROW_ORDER_ANGLE 0x93A4
#define GL_PACK_INVERT_MESA 0x8758
#define GL_NO_ERROR 0
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_UNSIGNED_BYTE 0x1401
#define GL_RGBA 0x1908
#define GL_BGRA_EXT 0x80E1
#define GL_RGBA8 0x8058
#define GL_DEPTH24_STENCIL8 0x88F0
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_LINEAR 0x2601
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_RENDERBUFFER_BINDING 0x8CA7
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_STENCIL_ATTACHMENT 0x8D20
#define GL_FRAMEBUFFER_DEFAULT 0x8218
#define GL_FRONT_LEFT 0x0400
#define GL_BACK_LEFT 0x0402
#define GL_FRONT 0x0404
#define GL_BACK 0x0405
#define GL_LEFT 0x0406
#define GL_FRONT_AND_BACK 0x0408
#define GL_DEPTH 0x1801
#define GL_STENCIL 0x1802
#define GL_DRAW_BUFFER 0x0C01
#define GL_DRAW_BUFFER0 0x8825
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#define GL_PACK_SKIP_ROWS 0x0D03
#define GL_PACK_SKIP_PIXELS 0x0D04
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING 0x88ED
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_PACK_ROW_LENGTH 0x0D02
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_NUM_EXTENSIONS 0x821D
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_COLOR_WRITEMASK 0x0C23
#define GL_TEXTURE_SWIZZLE_A 0x8E45
#define GL_ALPHA 0x1906
#define GL_ONE 1
#define GL_COLOR_CLEAR_VALUE 0x0C22

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef unsigned char GLubyte;

#ifndef NX2_GL_HOST_TEST
#define DYN_STUBS 4096   /* games ask for every function there is */
#define DYN_STUB_SIZE 20

__attribute__((visibility("hidden"))) void *nx2_gl_hostcall;
__attribute__((visibility("hidden"))) void *nx2_gl_dyn_slots[DYN_STUBS];
extern const char nx2_gl_dyn_stubs[] __attribute__((visibility("hidden")));

static void nx2_gl_noop_host(void) {}

/* Every top-level asm block leaves the section as it found it. A block that
 * ended in .data made the compiler's next functions part of .data: not
 * executable, so the first call ended the whole host program (session 49).
 * tools/make-overlay.py refuses libraries with such functions. */
__asm__(
	".pushsection .text\n"
	".balign 16\n"
	".hidden nx2_gl_dyn_stubs\n"
	"nx2_gl_dyn_stubs:\n"
	".set nx2_gloff, 0\n"
	".rept 4096\n"
	"	adrp x16, nx2_gl_dyn_slots + nx2_gloff\n"
	"	ldr  x16, [x16, :lo12:nx2_gl_dyn_slots + nx2_gloff]\n"
	"	adrp x17, nx2_gl_hostcall\n"
	"	ldr  x17, [x17, :lo12:nx2_gl_hostcall]\n"
	"	br   x17\n"
	".set nx2_gloff, nx2_gloff + 8\n"
	".endr\n"
	".popsection\n"
);

/* Direct pass-through GLES2/GLES3/GL1 entrypoints exported by libGLESv2.so.2.
 * Each symbol jumps straight into nx2_hostcall preserving all x0-x8, q0-q7
 * and stack arguments untouched. */
#define NX2_GL_PASSTHROUGH_LIST(X) \
	X(glActiveTexture) X(glAttachShader) X(glBindAttribLocation) X(glBindBuffer) \
	X(glBindRenderbuffer) X(glBindTexture) X(glBindVertexArray) X(glBlendColor) \
	X(glBlendEquation) X(glBlendEquationSeparate) X(glBlendFunc) X(glBlendFuncSeparate) \
	X(glBufferData) X(glBufferSubData) X(glCheckFramebufferStatus) X(glClearColor) \
	X(glClearDepthf) X(glClearStencil) X(glColorMask) X(glCompileShader) \
	X(glCompressedTexImage2D) X(glCompressedTexSubImage2D) X(glCopyTexImage2D) \
	X(glCopyTexSubImage2D) X(glCreateProgram) X(glCreateShader) X(glCullFace) \
	X(glDeleteBuffers) X(glDeleteProgram) X(glDeleteShader) X(glDeleteVertexArrays) \
	X(glDepthFunc) X(glDepthMask) X(glDepthRangef) X(glDetachShader) X(glDisable) \
	X(glDisableVertexAttribArray) X(glEnable) X(glEnableVertexAttribArray) \
	X(glFrontFace) X(glGenBuffers) X(glGenFramebuffers) X(glGenRenderbuffers) \
	X(glGenTextures) X(glGenVertexArrays) X(glGenerateMipmap) X(glGetActiveAttrib) \
	X(glGetActiveUniform) X(glGetAttachedShaders) X(glGetAttribLocation) \
	X(glGetBooleanv) X(glGetBufferParameteriv) X(glGetFloatv) \
	X(glGetProgramInfoLog) X(glGetProgramiv) \
	X(glGetRenderbufferParameteriv) X(glGetShaderInfoLog) X(glGetShaderPrecisionFormat) \
	X(glGetShaderSource) X(glGetShaderiv) X(glGetTexParameterfv) X(glGetTexParameteriv) \
	X(glGetUniformLocation) X(glGetUniformfv) X(glGetUniformiv) X(glGetVertexAttribPointerv) \
	X(glGetVertexAttribfv) X(glGetVertexAttribiv) X(glHint) X(glIsBuffer) X(glIsEnabled) \
	X(glIsFramebuffer) X(glIsProgram) X(glIsRenderbuffer) X(glIsShader) X(glIsTexture) \
	X(glLineWidth) X(glLinkProgram) X(glPixelStorei) X(glPolygonOffset) X(glReadPixels) \
	X(glReleaseShaderCompiler) X(glSampleCoverage) X(glScissor) \
	X(glShaderBinary) X(glShaderSource) X(glStencilFunc) X(glStencilFuncSeparate) \
	X(glStencilMask) X(glStencilMaskSeparate) X(glStencilOp) X(glStencilOpSeparate) \
	X(glTexParameterf) X(glTexParameterfv) X(glTexParameteri) \
	X(glTexParameteriv) X(glTexSubImage2D) X(glUniform1f) X(glUniform1fv) X(glUniform1i) \
	X(glUniform1iv) X(glUniform2f) X(glUniform2fv) X(glUniform2i) X(glUniform2iv) \
	X(glUniform3f) X(glUniform3fv) X(glUniform3i) X(glUniform3iv) X(glUniform4f) \
	X(glUniform4fv) X(glUniform4i) X(glUniform4iv) X(glUniformMatrix2fv) \
	X(glUniformMatrix3fv) X(glUniformMatrix4fv) X(glUseProgram) X(glValidateProgram) \
	X(glVertexAttrib1f) X(glVertexAttrib1fv) X(glVertexAttrib2f) X(glVertexAttrib2fv) \
	X(glVertexAttrib3f) X(glVertexAttrib3fv) X(glVertexAttrib4f) X(glVertexAttrib4fv) \
	X(glVertexAttribPointer) X(glViewport) \
	/* GLES 3.0 core */ \
	X(glClearBufferfi) X(glRenderbufferStorageMultisample) \
	X(glTexStorage2D) X(glTexStorage3D) X(glTexImage3D) X(glTexSubImage3D) \
	X(glCopyBufferSubData) X(glMapBufferRange) X(glUnmapBuffer) X(glFlushMappedBufferRange) \
	X(glBindBufferBase) X(glBindBufferRange) X(glGetUniformBlockIndex) \
	X(glUniformBlockBinding) X(glGenSamplers) X(glDeleteSamplers) X(glBindSampler) \
	X(glSamplerParameteri) X(glSamplerParameterf) X(glFenceSync) X(glDeleteSync) \
	X(glClientWaitSync) X(glWaitSync) \
	X(glVertexAttribDivisor) X(glVertexAttribIPointer) X(glGetIntegeri_v) \
	/* Legacy GL 1.x symbols statically referenced by libQt6Gui */ \
	X(glLoadIdentity) X(glLoadMatrixf) X(glMatrixMode) X(glOrtho)

enum {
#define X(name) GLIDX_##name,
	NX2_GL_PASSTHROUGH_LIST(X)
#undef X
	GLIDX_COUNT
};

static const char *const gl_pass_names[GLIDX_COUNT] = {
#define X(name) #name,
	NX2_GL_PASSTHROUGH_LIST(X)
#undef X
};

/* Helper macro using C stringification for exact slot offsets */
#define NX2_DEF_STUB(name) \
	__asm__( \
		".pushsection .text\n" \
		".balign 4\n" \
		".global " #name "\n" \
		".type " #name ", %function\n" \
		#name ":\n" \
		"	adrp x16, nx2_gl_slot_" #name "\n" \
		"	ldr  x16, [x16, :lo12:nx2_gl_slot_" #name "]\n" \
		"	adrp x17, nx2_gl_hostcall\n" \
		"	ldr  x17, [x17, :lo12:nx2_gl_hostcall]\n" \
		"	br   x17\n" \
		".size " #name ", . - " #name "\n" \
		".popsection\n" \
		".pushsection .data\n" \
		".balign 8\n" \
		".hidden nx2_gl_slot_" #name "\n" \
		"nx2_gl_slot_" #name ":\n" \
		"	.quad 0\n" \
		".popsection\n" \
	); \
	extern void *nx2_gl_slot_##name __attribute__((visibility("hidden")));

NX2_GL_PASSTHROUGH_LIST(NX2_DEF_STUB)

static void **const gl_pass_slot_ptrs[GLIDX_COUNT] = {
#define X(name) &nx2_gl_slot_##name,
	NX2_GL_PASSTHROUGH_LIST(X)
#undef X
};

/* ---- Host bridge init & dynamic wrapper pool ---- */
static pthread_mutex_t gl_lock = PTHREAD_MUTEX_INITIALIZER;
static int gl_inited;
static int gl_available;
static size_t gl_dyn_count;
#endif

/* Host function pointers (wrapped through nx2_gl_dyn_stubs) used internally */
static void (*p_glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
static void (*p_glViewport)(GLint, GLint, GLsizei, GLsizei);
static void (*p_glScissor)(GLint, GLint, GLsizei, GLsizei);
static void (*p_glEnable)(GLenum);
static void (*p_glDisable)(GLenum);
static void (*p_glReadBuffer)(GLenum);
static void (*p_glDrawBuffers)(GLsizei, const GLenum *);
static void (*p_glInvalidateFramebuffer)(GLenum, GLsizei, const GLenum *);
static void (*p_glInvalidateSubFramebuffer)(GLenum, GLsizei, const GLenum *, GLint, GLint, GLsizei, GLsizei);
static void (*p_glGetFramebufferAttachmentParameteriv)(GLenum, GLenum, GLenum, GLint *);
static void (*p_glFramebufferTexture)(GLenum, GLenum, GLuint, GLint);
static void (*p_glFramebufferTextureLayer)(GLenum, GLenum, GLuint, GLint, GLint);
static void (*p_glClearBufferiv)(GLenum, GLint, const GLint *);
static void (*p_glClearBufferuiv)(GLenum, GLint, const GLuint *);
static void (*p_glClearBufferfv)(GLenum, GLint, const GLfloat *);
static void (*p_glBindFramebuffer)(GLenum, GLuint);
static void (*p_glGetIntegerv)(GLenum, GLint *);
static void (*p_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
static void (*p_glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
static void (*p_glDeleteFramebuffers)(GLsizei, const GLuint *);
static void (*p_glDeleteTextures)(GLsizei, const GLuint *);
static void (*p_glDeleteRenderbuffers)(GLsizei, const GLuint *);
static void (*p_glClear)(GLbitfield);
static void (*p_glDrawArrays)(GLenum, GLint, GLsizei);
static void (*p_glDrawElements)(GLenum, GLsizei, GLenum, const void *);
static void (*p_glDrawRangeElements)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *);
static void (*p_glDrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei);
static void (*p_glDrawElementsInstanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
static void (*p_glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
static void (*p_glFlush)(void);
static void (*p_glFinish)(void);
static const GLubyte *(*p_glGetString)(GLenum);
static const GLubyte *(*p_glGetStringi)(GLenum, GLuint);
static void (*p_glGenFramebuffers)(GLsizei, GLuint *);
static void (*p_glGenTextures)(GLsizei, GLuint *);
static void (*p_glGenRenderbuffers)(GLsizei, GLuint *);
static void (*p_glBindTexture)(GLenum, GLuint);
static void (*p_glBindRenderbuffer)(GLenum, GLuint);
static void (*p_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
static void (*p_glTexParameteri)(GLenum, GLenum, GLint);
static void (*p_glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
static void (*p_glPixelStorei)(GLenum, GLint);
static void (*p_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
static void (*p_glBindBuffer)(GLenum, GLuint);
static void (*p_glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
static void (*p_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
static void (*p_glGetBooleanv)(GLenum, GLboolean *);
static void (*p_glGetFloatv)(GLenum, GLfloat *);
/* optional: only desktop OpenGL has it */
static void (*p_glDrawBuffer)(GLenum);
/* optional: draw calls of ES 3.1/3.2 and extensions */
static void (*p_glDrawElementsBaseVertex)(GLenum, GLsizei, GLenum, const void *, GLint);
static void (*p_glDrawRangeElementsBaseVertex)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *, GLint);
static void (*p_glDrawElementsInstancedBaseVertex)(GLenum, GLsizei, GLenum, const void *, GLsizei, GLint);
static void (*p_glDrawArraysInstancedBaseInstance)(GLenum, GLint, GLsizei, GLsizei, GLuint);
static void (*p_glDrawElementsInstancedBaseInstance)(GLenum, GLsizei, GLenum, const void *, GLsizei, GLuint);
static void (*p_glDrawElementsInstancedBaseVertexBaseInstance)(GLenum, GLsizei, GLenum, const void *, GLsizei,
								GLint, GLuint);
static void (*p_glDrawArraysIndirect)(GLenum, const void *);
static void (*p_glDrawElementsIndirect)(GLenum, GLenum, const void *);
static void (*p_glMultiDrawArrays)(GLenum, const GLint *, const GLsizei *, GLsizei);
static void (*p_glMultiDrawElements)(GLenum, const GLsizei *, GLenum, const void *const *, GLsizei);
static void (*p_glMultiDrawElementsBaseVertex)(GLenum, const GLsizei *, GLenum, const void *const *, GLsizei,
					       const GLint *);
static GLenum (*p_glCheckFramebufferStatus)(GLenum);
static GLenum (*p_glGetError)(void);

#ifndef NX2_GL_HOST_TEST
static void *wrap_host_fn_locked(void *host_fn)
{
	if (!host_fn)
		return NULL;
	for (size_t i = 0; i < gl_dyn_count; i++) {
		if (nx2_gl_dyn_slots[i] == host_fn)
			return (void *)(nx2_gl_dyn_stubs + i * DYN_STUB_SIZE);
	}
	if (gl_dyn_count >= DYN_STUBS)
		return NULL;
	size_t idx = gl_dyn_count++;
	nx2_gl_dyn_slots[idx] = host_fn;
	return (void *)(nx2_gl_dyn_stubs + idx * DYN_STUB_SIZE);
}

__attribute__((visibility("default")))
void *nx2_gl_host_sym(const char *name)
{
	if (!name || !*name)
		return NULL;
	return (void *)(uintptr_t)syscall(NX2_SYS_GPU_SYM, name);
}

__attribute__((visibility("default")))
void *nx2_gl_wrap_host_fn(void *host_fn)
{
	if (!host_fn)
		return NULL;
	pthread_mutex_lock(&gl_lock);
	void *r = wrap_host_fn_locked(host_fn);
	pthread_mutex_unlock(&gl_lock);
	return r;
}

static void *resolve_wrapped_locked(const char *name)
{
	void *hf = nx2_gl_host_sym(name);
	return hf ? wrap_host_fn_locked(hf) : NULL;
}
#define resolve_optional_locked resolve_wrapped_locked

#else
static void *resolve_wrapped_locked(const char *name);
static void *resolve_optional_locked(const char *name);
#endif

static void load_transfer_functions(void)
{
	p_glTexSubImage2D = resolve_wrapped_locked("glTexSubImage2D");
	p_glViewport = resolve_wrapped_locked("glViewport");
	p_glScissor = resolve_wrapped_locked("glScissor");
	p_glEnable = resolve_wrapped_locked("glEnable");
	p_glDisable = resolve_wrapped_locked("glDisable");
	p_glReadBuffer = resolve_wrapped_locked("glReadBuffer");
	p_glDrawBuffers = resolve_wrapped_locked("glDrawBuffers");
	p_glDrawBuffer = resolve_optional_locked("glDrawBuffer");
	p_glInvalidateFramebuffer = resolve_wrapped_locked("glInvalidateFramebuffer");
	p_glInvalidateSubFramebuffer = resolve_wrapped_locked("glInvalidateSubFramebuffer");
	p_glGetFramebufferAttachmentParameteriv = resolve_wrapped_locked("glGetFramebufferAttachmentParameteriv");
	p_glFramebufferTexture = resolve_wrapped_locked("glFramebufferTexture");
	p_glFramebufferTextureLayer = resolve_wrapped_locked("glFramebufferTextureLayer");
	p_glClearBufferiv = resolve_wrapped_locked("glClearBufferiv");
	p_glClearBufferuiv = resolve_wrapped_locked("glClearBufferuiv");
	p_glClearBufferfv = resolve_wrapped_locked("glClearBufferfv");
	p_glBindFramebuffer = resolve_wrapped_locked("glBindFramebuffer");
	p_glGetIntegerv = resolve_wrapped_locked("glGetIntegerv");
	p_glFramebufferTexture2D = resolve_wrapped_locked("glFramebufferTexture2D");
	p_glFramebufferRenderbuffer = resolve_wrapped_locked("glFramebufferRenderbuffer");
	p_glDeleteFramebuffers = resolve_wrapped_locked("glDeleteFramebuffers");
	p_glDeleteTextures = resolve_wrapped_locked("glDeleteTextures");
	p_glDeleteRenderbuffers = resolve_wrapped_locked("glDeleteRenderbuffers");
	p_glClear = resolve_wrapped_locked("glClear");
	p_glDrawArrays = resolve_wrapped_locked("glDrawArrays");
	p_glDrawElements = resolve_wrapped_locked("glDrawElements");
	p_glDrawRangeElements = resolve_wrapped_locked("glDrawRangeElements");
	p_glDrawArraysInstanced = resolve_wrapped_locked("glDrawArraysInstanced");
	p_glDrawElementsInstanced = resolve_wrapped_locked("glDrawElementsInstanced");
	p_glBlitFramebuffer = resolve_wrapped_locked("glBlitFramebuffer");
	p_glFlush = resolve_wrapped_locked("glFlush");
	p_glFinish = resolve_wrapped_locked("glFinish");
	p_glGetString = resolve_wrapped_locked("glGetString");
	p_glGetStringi = resolve_wrapped_locked("glGetStringi");
	p_glGenFramebuffers = resolve_wrapped_locked("glGenFramebuffers");
	p_glGenTextures = resolve_wrapped_locked("glGenTextures");
	p_glGenRenderbuffers = resolve_wrapped_locked("glGenRenderbuffers");
	p_glBindTexture = resolve_wrapped_locked("glBindTexture");
	p_glBindRenderbuffer = resolve_wrapped_locked("glBindRenderbuffer");
	p_glTexImage2D = resolve_wrapped_locked("glTexImage2D");
	p_glTexParameteri = resolve_wrapped_locked("glTexParameteri");
	p_glRenderbufferStorage = resolve_wrapped_locked("glRenderbufferStorage");
	p_glPixelStorei = resolve_wrapped_locked("glPixelStorei");
	p_glReadPixels = resolve_wrapped_locked("glReadPixels");
	p_glBindBuffer = resolve_wrapped_locked("glBindBuffer");
	p_glColorMask = resolve_wrapped_locked("glColorMask");
	p_glClearColor = resolve_wrapped_locked("glClearColor");
	p_glGetBooleanv = resolve_wrapped_locked("glGetBooleanv");
	p_glGetFloatv = resolve_wrapped_locked("glGetFloatv");
	p_glDrawElementsBaseVertex = resolve_optional_locked("glDrawElementsBaseVertex");
	p_glDrawRangeElementsBaseVertex = resolve_optional_locked("glDrawRangeElementsBaseVertex");
	p_glDrawElementsInstancedBaseVertex = resolve_optional_locked("glDrawElementsInstancedBaseVertex");
	p_glDrawArraysInstancedBaseInstance = resolve_optional_locked("glDrawArraysInstancedBaseInstance");
	p_glDrawElementsInstancedBaseInstance = resolve_optional_locked("glDrawElementsInstancedBaseInstance");
	p_glDrawElementsInstancedBaseVertexBaseInstance =
		resolve_optional_locked("glDrawElementsInstancedBaseVertexBaseInstance");
	p_glDrawArraysIndirect = resolve_optional_locked("glDrawArraysIndirect");
	p_glDrawElementsIndirect = resolve_optional_locked("glDrawElementsIndirect");
	p_glMultiDrawArrays = resolve_optional_locked("glMultiDrawArrays");
	p_glMultiDrawElements = resolve_optional_locked("glMultiDrawElements");
	p_glMultiDrawElementsBaseVertex = resolve_optional_locked("glMultiDrawElementsBaseVertex");
	p_glCheckFramebufferStatus = resolve_wrapped_locked("glCheckFramebufferStatus");
	p_glGetError = resolve_wrapped_locked("glGetError");
}

#ifndef NX2_GL_HOST_TEST
__attribute__((visibility("default")))
int nx2_gl_bridge_init(void)
{
	pthread_mutex_lock(&gl_lock);
	if (gl_inited) {
		int ok = gl_available;
		pthread_mutex_unlock(&gl_lock);
		return ok ? 0 : -1;
	}
	gl_inited = 1;
	struct nx2_gpu_info gi;
	memset(&gi, 0, sizeof(gi));
	if (syscall(NX2_SYS_GPU_INFO, &gi) != 0 || !(gi.flags & NX2_GPU_FLAG_EGL_GLES) || !gi.hostcall_entry) {
		pthread_mutex_unlock(&gl_lock);
		return -1;
	}
	nx2_gl_hostcall = (void *)(uintptr_t)gi.hostcall_entry;
	for (int i = 0; i < GLIDX_COUNT; i++) {
		void *hf = nx2_gl_host_sym(gl_pass_names[i]);
		*gl_pass_slot_ptrs[i] = hf ? hf : (void *)nx2_gl_noop_host;
	}
	load_transfer_functions();
	gl_available = p_glGetString && p_glGetIntegerv && p_glGetFramebufferAttachmentParameteriv &&
			p_glFinish && p_glReadPixels && p_glBindFramebuffer && p_glPixelStorei;
	pthread_mutex_unlock(&gl_lock);
	return gl_available ? 0 : -1;
}

__attribute__((constructor))
static void gl_ctor(void)
{
	(void)nx2_gl_bridge_init();
}

#endif

/* One GL namespace per share group. FBOs are context-local, so never
 * cache a numeric FBO in the shared object table. Query the actual colour
 * attachment while the producing context is still current. */
struct db_object {
	struct db_object *next;
	GLuint id;
	int rb;
	struct nx2_egl_image *image;
};
/* Objects of closed window surfaces. Only a context of their own share
 * group may delete them, so they wait until one is current again. */
struct backing {
	struct backing *next;
	GLuint fbo, tex, rb;
};
struct db_group {
	struct db_object *objects;
	struct backing *garbage;   /* textures and renderbuffers: shared names */
	uint64_t serial;
	unsigned contexts;
};
struct db_context {
	struct db_context *next;
	struct db_group *group;
	void *handle;
	uint64_t serial;
	unsigned users;
	int destroyed, dirty, initialized;
	int es3, reverse, invert, pack_rows, unpack_rows, pbo;
	int bgra_read, bgra_tex;
	struct backing *garbage;   /* framebuffers: names of this context */
	char *extensions;
	GLuint default_fbo;
	GLenum pending_error;
	uint8_t *scratch;
	size_t capacity;
};

static pthread_mutex_t db_lock = PTHREAD_MUTEX_INITIALIZER;
static struct db_context *contexts;
static struct nx2_egl_image *images;
static __thread struct db_context *current;
static __thread struct nx2_gl_frame *frame;

static void image_drop(struct nx2_egl_image *image)
{
	if (!--image->refs) {
		image->release(image->map);
		free(image);
	}
}

void nx2_gl_publish_image(struct nx2_egl_image *image)
{
	pthread_mutex_lock(&db_lock);
	image->refs = 1;
	image->next = images;
	images = image;
	pthread_mutex_unlock(&db_lock);
}

int nx2_gl_destroy_image(void *ptr)
{
	pthread_mutex_lock(&db_lock);
	struct nx2_egl_image **it = &images;
	while (*it && *it != ptr)
		it = &(*it)->next;
	struct nx2_egl_image *image = *it;
	int rc = image ? 0 : -1;
	if (image) {
		*it = image->next;
		image_drop(image);
	}
	pthread_mutex_unlock(&db_lock);
	return rc;
}

static struct db_context *find_context(void *handle)
{
	for (struct db_context *c = contexts; c; c = c->next)
		if (!c->destroyed && c->handle == handle)
			return c;
	return NULL;
}

int nx2_gl_register_context(void *handle, void *share)
{
	struct db_context *c = calloc(1, sizeof(*c));
	if (!c)
		return -1;
	pthread_mutex_lock(&db_lock);
	struct db_context *parent = find_context(share);
	c->group = parent ? parent->group : share ? NULL : calloc(1, sizeof(*c->group));
	if (!c->group || c->group->contexts == UINT_MAX) {
		pthread_mutex_unlock(&db_lock);
		free(c);
		return -1;
	}
	static uint64_t serial;
	if (!c->group->serial)
		c->group->serial = ++serial;
	c->serial = ++serial;
	++c->group->contexts;
	c->handle = handle;
	c->next = contexts;
	contexts = c;
	pthread_mutex_unlock(&db_lock);
	return 0;
}

static void remove_object(struct db_object **link)
{
	struct db_object *obj = *link;
	*link = obj->next;
	image_drop(obj->image);
	free(obj);
}

static void free_backings(struct backing **list)
{
	while (*list) {
		struct backing *b = *list;
		*list = b->next;
		free(b);
	}
}

static void collect_context(struct db_context *c)
{
	if (!c || !c->destroyed || c->users)
		return;
	struct db_context **it = &contexts;
	while (*it != c)
		it = &(*it)->next;
	*it = c->next;
	free_backings(&c->garbage);   /* the names died with the context */
	if (!--c->group->contexts) {
		while (c->group->objects)
			remove_object(&c->group->objects);
		free_backings(&c->group->garbage);
		free(c->group);
	}
	free(c->extensions);
	free(c->scratch);
	free(c);
}

void nx2_gl_destroy_context(void *handle)
{
	pthread_mutex_lock(&db_lock);
	struct db_context *c = find_context(handle);
	if (c) {
		c->destroyed = 1;
		collect_context(c);
	}
	pthread_mutex_unlock(&db_lock);
}

void nx2_gl_current_context(void *handle)
{
	pthread_mutex_lock(&db_lock);
	if (current) {
		--current->users;
		collect_context(current);
	}
	current = find_context(handle);
	if (current)
		++current->users;
	if (current && !current->initialized) {
		current->initialized = 1;
		const char *v = (const char *)p_glGetString(GL_VERSION);
		current->es3 = v && strncmp(v, "OpenGL ES 2.", 12) != 0;
		static const char *const want[] = {
			"GL_ANGLE_pack_reverse_row_order", "GL_MESA_pack_invert", "GL_NV_pack_subimage",
			"GL_EXT_unpack_subimage", "GL_NV_pixel_buffer_object", "GL_EXT_read_format_bgra",
			"GL_EXT_texture_format_BGRA8888"
		};
		int has[7] = {0};
		if (current->es3) {
			/* one by one: a core profile has no list of them, and
			 * asking for it leaves the program an error to find */
			GLint n = 0;
			p_glGetIntegerv(GL_NUM_EXTENSIONS, &n);
			for (GLint i = 0; i < n; i++) {
				const char *e = (const char *)p_glGetStringi(GL_EXTENSIONS, (GLuint)i);
				for (int k = 0; e && k < 7; k++)
					has[k] |= !strcmp(e, want[k]);
			}
		} else {
			const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
			for (int k = 0; ext && k < 7; k++)
				has[k] = strstr(ext, want[k]) != NULL;
		}
		current->reverse = has[0];
		current->invert = has[1];
		current->pack_rows = current->es3 || has[2];
		current->unpack_rows = current->es3 || has[3];
		current->pbo = current->es3 || has[4];
		current->bgra_read = has[5] || (v && strncmp(v, "OpenGL ES", 9));   /* desktop OpenGL always has these */
		current->bgra_tex = has[6];
	}
	struct backing *fbos = NULL, *shared = NULL;
	if (current) {
		fbos = current->garbage;
		shared = current->group->garbage;
		current->garbage = current->group->garbage = NULL;
	}
	pthread_mutex_unlock(&db_lock);
	for (struct backing *b = fbos; b; b = b->next)
		p_glDeleteFramebuffers(1, &b->fbo);
	for (struct backing *b = shared; b; b = b->next)
		nx2_gl_destroy_backing_fbo(0, b->tex, b->rb);
	free_backings(&fbos);
	free_backings(&shared);
}

/* A window surface may be closed while its context is current in another
 * thread or in none. Deleting the names in whatever context happens to be
 * current would hit foreign objects; not deleting them leaked the colour
 * and depth buffers of every tooltip and menu. */
void nx2_gl_drop_backing(struct nx2_gl_owner owner, uint32_t fbo, uint32_t tex, uint32_t rb)
{
	if (current && current->serial == owner.context) {
		nx2_gl_destroy_backing_fbo(fbo, tex, rb);
		return;
	}
	struct backing *f = fbo ? calloc(1, sizeof(*f)) : NULL;
	struct backing *t = tex || rb ? calloc(1, sizeof(*t)) : NULL;
	pthread_mutex_lock(&db_lock);
	for (struct db_context *c = contexts; c; c = c->next) {
		if (f && c->serial == owner.context) {
			*f = (struct backing){ .next = c->garbage, .fbo = fbo };
			c->garbage = f;
			f = NULL;
		}
		/* the share group may outlive the context */
		if (t && c->group->serial == owner.group) {
			*t = (struct backing){ .next = c->group->garbage, .tex = tex, .rb = rb };
			c->group->garbage = t;
			t = NULL;
		}
	}
	pthread_mutex_unlock(&db_lock);
	free(f);
	free(t);
}

/* A host context's address can come back after eglDestroyContext, its
 * framebuffer names do not: identify it by a serial number. */
struct nx2_gl_owner nx2_gl_current_owner(void)
{
	return current ? (struct nx2_gl_owner){ current->serial, current->group->serial }
		       : (struct nx2_gl_owner){0};
}

/* The frame of the window surface this thread draws to (NULL: none). */
void nx2_gl_set_frame(struct nx2_gl_frame *f)
{
	frame = f;
}

static void save_error(GLenum error)
{
	if (current && !current->pending_error)
		current->pending_error = error;
}

__attribute__((visibility("default")))
GLenum glGetError(void)
{
	if (current && current->pending_error) {
		GLenum error = current->pending_error;
		current->pending_error = 0;
		return error;
	}
	return p_glGetError ? p_glGetError() : GL_NO_ERROR;
}

static int on_window(GLenum target);

static GLuint binding(GLenum name)
{
	GLint value = 0;
	p_glGetIntegerv(name, &value);
	return (GLuint)value;
}

static const GLenum pixel_keys[] = {
	GL_PACK_ALIGNMENT, GL_UNPACK_ALIGNMENT,
	GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS,
	GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_PIXELS,
	GL_UNPACK_IMAGE_HEIGHT, GL_UNPACK_SKIP_IMAGES,
	GL_PACK_REVERSE_ROW_ORDER_ANGLE, GL_PACK_INVERT_MESA
};
#define PIXEL_KEYS (sizeof(pixel_keys) / sizeof(*pixel_keys))

static int has_pixel_key(GLenum key)
{
	switch (key) {
	case GL_PACK_ALIGNMENT: case GL_UNPACK_ALIGNMENT: return 1;
	case GL_PACK_ROW_LENGTH: case GL_PACK_SKIP_ROWS: case GL_PACK_SKIP_PIXELS: return current->pack_rows;
	case GL_UNPACK_ROW_LENGTH: case GL_UNPACK_SKIP_ROWS: case GL_UNPACK_SKIP_PIXELS: return current->unpack_rows;
	case GL_PACK_REVERSE_ROW_ORDER_ANGLE: return current->reverse;
	case GL_PACK_INVERT_MESA: return current->invert;
	default: return current->es3;
	}
}

struct transfer_state {
	GLint pixel[PIXEL_KEYS], viewport[4], scissor[4];
	GLuint draw, read, pack, unpack, tex, rb;
	int enabled;
};

static void end_transfer(const struct transfer_state *s)
{
	for (size_t i = 0; i < PIXEL_KEYS; i++)
		if (has_pixel_key(pixel_keys[i]))
			p_glPixelStorei(pixel_keys[i], s->pixel[i]);
	if (current->pbo) {
		p_glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pack);
		p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, s->unpack);
	}
	if (current->es3) {
		p_glBindFramebuffer(GL_READ_FRAMEBUFFER, s->read);
		p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s->draw);
	} else {
		p_glBindFramebuffer(GL_FRAMEBUFFER, s->draw);
	}
	p_glBindTexture(GL_TEXTURE_2D, s->tex);
	p_glBindRenderbuffer(GL_RENDERBUFFER, s->rb);
	p_glViewport(s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3]);
	p_glScissor(s->scissor[0], s->scissor[1], s->scissor[2], s->scissor[3]);
	if (s->enabled)
		p_glEnable(GL_SCISSOR_TEST);
}

static int begin_transfer(struct transfer_state *s, uint32_t w, uint32_t h)
{
	if (!current || !w || !h || (uint64_t)w * h > INT32_MAX / 4 ||
	    !p_glGetIntegerv || !p_glPixelStorei || !p_glBindBuffer || !p_glBindFramebuffer ||
	    !p_glBindTexture || !p_glBindRenderbuffer || !p_glGetError || !p_glEnable ||
	    !p_glDisable || !p_glScissor || !p_glViewport)
		return -1;
	save_error(p_glGetError());
	s->draw = binding(GL_FRAMEBUFFER_BINDING);
	s->tex = binding(GL_TEXTURE_BINDING_2D);
	s->rb = binding(GL_RENDERBUFFER_BINDING);
	s->enabled = binding(GL_SCISSOR_TEST);
	p_glGetIntegerv(GL_VIEWPORT, s->viewport);
	p_glGetIntegerv(GL_SCISSOR_BOX, s->scissor);
	for (size_t i = 0; i < PIXEL_KEYS; i++)
		if (has_pixel_key(pixel_keys[i]))
			p_glGetIntegerv(pixel_keys[i], &s->pixel[i]);
	if (current->es3)
		s->read = binding(GL_READ_FRAMEBUFFER_BINDING);
	if (current->pbo) {
		s->pack = binding(GL_PIXEL_PACK_BUFFER_BINDING);
		s->unpack = binding(GL_PIXEL_UNPACK_BUFFER_BINDING);
	}
	if (p_glGetError() != GL_NO_ERROR)
		return -1;
	if (current->pbo) {
		p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	}
	for (size_t i = 0; i < PIXEL_KEYS; i++)
		if (has_pixel_key(pixel_keys[i]))
			p_glPixelStorei(pixel_keys[i], i < 2 ? 4 : 0);
	p_glDisable(GL_SCISSOR_TEST);
	p_glViewport(0, 0, w, h);
	if (p_glGetError() == GL_NO_ERROR)
		return 0;
	end_transfer(s);
	return -1;
}

static uint8_t *scratch_buffer(size_t bytes)
{
	if (bytes > current->capacity) {
		void *buf = realloc(current->scratch, bytes);
		if (!buf)
			return NULL;
		current->scratch = buf;
		current->capacity = bytes;
	}
	return current->scratch;
}

/* KWin's DRM layer, EGLImageTexture, offscreen thumbnails and Qt's
 * internal windows already encode FlipY. Texel row zero == DMA row zero.
 * Ordinary EGL window backings instead have GL's lower-left origin. */
__attribute__((visibility("default")))
int nx2_gl_readback_fbo(uint32_t fbo, uint32_t w, uint32_t h,
			void *dst, uint32_t dst_pitch, int flip_y, int swap_rb)
{
	struct transfer_state state;
	if (!dst || !nx2_buffer_fits(w, h, dst_pitch, 0, SIZE_MAX) ||
	    !p_glReadPixels || !p_glCheckFramebufferStatus ||
	    (current && current->es3 && !p_glReadBuffer) || begin_transfer(&state, w, h))
		return -1;
	int rc = -1;
	GLenum target = current->es3 ? GL_READ_FRAMEBUFFER : GL_FRAMEBUFFER;
	p_glBindFramebuffer(target, fbo);
	if (p_glGetError() || p_glCheckFramebufferStatus(target) != GL_FRAMEBUFFER_COMPLETE)
		goto restore;
	/* GL_READ_BUFFER belongs to this FBO, not the previously bound one. */
	GLuint source = current->es3 ? binding(GL_READ_BUFFER) : GL_COLOR_ATTACHMENT0;
	if (p_glGetError())
		goto restore;
	if (source != GL_COLOR_ATTACHMENT0)
		p_glReadBuffer(GL_COLOR_ATTACHMENT0);
	/* glReadPixels to client memory completes all earlier commands. Let GL
	 * write the final layout where it can: BGRA order, row pitch and the
	 * vertical flip then cost one copy instead of three. */
	int bgra = swap_rb && current->bgra_read;
	if (!p_glGetError() && bgra == !!swap_rb && (!flip_y || current->invert || current->reverse) &&
	    (current->pack_rows || dst_pitch == w * 4)) {
		if (current->pack_rows)
			p_glPixelStorei(GL_PACK_ROW_LENGTH, dst_pitch / 4);
		if (flip_y)
			p_glPixelStorei(current->invert ? GL_PACK_INVERT_MESA : GL_PACK_REVERSE_ROW_ORDER_ANGLE, 1);
		p_glReadPixels(0, 0, w, h, bgra ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, dst);
		if (!p_glGetError())
			rc = 0;
		if (current->pack_rows)
			p_glPixelStorei(GL_PACK_ROW_LENGTH, 0);
		if (flip_y)
			p_glPixelStorei(current->invert ? GL_PACK_INVERT_MESA : GL_PACK_REVERSE_ROW_ORDER_ANGLE, 0);
	}
	uint8_t *pixels = rc ? scratch_buffer((size_t)w * h * 4) : NULL;
	if (pixels) {
		p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
		if (!p_glGetError()) {
			nx2_copy_pixels(dst, dst_pitch, pixels, w * 4, w, h, flip_y, swap_rb, 0);
			rc = 0;
		}
	}
	if (source != GL_COLOR_ATTACHMENT0)
		p_glReadBuffer(source);
restore:
	end_transfer(&state);
	return rc;
}

static struct db_object **object_link(int rb, GLuint name)
{
	struct db_object **link = &current->group->objects;
	while (*link && ((*link)->id != name || (*link)->rb != rb))
		link = &(*link)->next;
	return link;
}

static void mark_draw_fbo_dirty(void)
{
	if (!current)
		return;
	current->dirty = 1;
	if (frame && !frame->started && current->default_fbo &&
	    binding(GL_FRAMEBUFFER_BINDING) == current->default_fbo) {
		frame->started = 1;
		frame->begin(frame);
	}
}

static int swap_rb_format(uint32_t f)
{
	return f == 0x34325258u || f == 0x34325241u;
}

/* All changes of draw FBO or its colour attachment call this before
 * mutating GL. Serialize with image replacement, deletion and import:
 * a mapping cannot disappear or be recycled during the readback. */
__attribute__((visibility("default")))
int nx2_gl_sync_dmabufs(void)
{
	if (!current || !current->dirty)
		return 0;
	int result = 0;
	pthread_mutex_lock(&db_lock);
	if (current->group->objects) {
		GLuint fbo = binding(GL_FRAMEBUFFER_BINDING);
		if (fbo && fbo != current->default_fbo) {
			GLint kind = 0, id = 0, level = 0;
			p_glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
							      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &kind);
			if (kind == GL_TEXTURE || kind == GL_RENDERBUFFER) {
				p_glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
								      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &id);
				if (kind == GL_TEXTURE)
					p_glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
									      GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL, &level);
				struct db_object *obj = *object_link(kind == GL_RENDERBUFFER, id);
				if (!level && obj) {
					struct nx2_egl_image *i = obj->image;
					result = nx2_gl_readback_fbo(fbo, i->width, i->height, i->vaddr,
								     i->pitch, 0, swap_rb_format(i->fourcc));
				}
			}
		}
	}
	current->dirty = result != 0;
	pthread_mutex_unlock(&db_lock);
	return result;
}

__attribute__((visibility("default")))
void nx2_gl_set_default_fbo(uint32_t fbo, uint32_t w, uint32_t h)
{
	if (!current)
		return;
	/* eglMakeCurrent must leave explicit FBO bindings intact. */
	GLuint old = current->default_fbo;
	current->default_fbo = fbo;
	if (binding(GL_FRAMEBUFFER_BINDING) == old)
		p_glBindFramebuffer(current->es3 ? GL_DRAW_FRAMEBUFFER : GL_FRAMEBUFFER, fbo);
	if (current->es3 && binding(GL_READ_FRAMEBUFFER_BINDING) == old)
		p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
	(void)w;
	(void)h;
}

/* New storage shows whatever used the GPU memory before: parts of other
 * windows, red and blue swapped, upside down or in the tile pattern of
 * block-linear memory (hardware session 49). Never let that reach the
 * screen, even if a program presents a buffer it has not drawn. Called
 * between begin_transfer and end_transfer: scissor test is off. */
static void clear_backing(GLuint fbo)
{
	if (!p_glClear || !p_glClearColor || !p_glColorMask || !p_glGetBooleanv || !p_glGetFloatv)
		return;
	GLboolean mask[4] = {1, 1, 1, 1};
	GLfloat color[4] = {0};
	GLenum target = current->es3 ? GL_DRAW_FRAMEBUFFER : GL_FRAMEBUFFER;
	p_glGetBooleanv(GL_COLOR_WRITEMASK, mask);
	p_glGetFloatv(GL_COLOR_CLEAR_VALUE, color);
	GLuint old = binding(GL_FRAMEBUFFER_BINDING);
	p_glBindFramebuffer(target, fbo);
	p_glColorMask(1, 1, 1, 1);
	p_glClearColor(0, 0, 0, 0);
	p_glClear(GL_COLOR_BUFFER_BIT);
	p_glClearColor(color[0], color[1], color[2], color[3]);
	p_glColorMask(mask[0], mask[1], mask[2], mask[3]);
	p_glBindFramebuffer(target, old);
	(void)p_glGetError();
}

__attribute__((visibility("default")))
uint32_t nx2_gl_create_backing_fbo(uint32_t w, uint32_t h, uint32_t *out_color_tex, uint32_t *out_ds_rb)
{
	if (!p_glGenFramebuffers || !p_glGenTextures || !p_glBindFramebuffer || !p_glBindTexture ||
	    !p_glTexImage2D || !p_glFramebufferTexture2D)
		return 0;
	if (!w) w = 1;
	if (!h) h = 1;
	struct transfer_state state;
	if (begin_transfer(&state, w, h))
		return 0;
	GLuint fbo = 0, tex = 0, rb = 0;
	p_glGenFramebuffers(1, &fbo);
	p_glGenTextures(1, &tex);
	p_glBindTexture(GL_TEXTURE_2D, tex);
	p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	if (!tex || !fbo || (p_glGetError && p_glGetError() != GL_NO_ERROR)) {
		end_transfer(&state);
		nx2_gl_destroy_backing_fbo(fbo, tex, 0);
		return 0;
	}
	if (p_glTexParameteri) {
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}
	p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	if (p_glGenRenderbuffers && p_glBindRenderbuffer && p_glRenderbufferStorage && p_glFramebufferRenderbuffer) {
		p_glGenRenderbuffers(1, &rb);
		p_glBindRenderbuffer(GL_RENDERBUFFER, rb);
		if (p_glGetError)
			(void)p_glGetError();
		p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)w, (GLsizei)h);
		if (p_glGetError && p_glGetError() != GL_NO_ERROR) {
			/* Fallback for strict ES 2.0 contexts without OES_packed_depth_stencil */
			p_glRenderbufferStorage(GL_RENDERBUFFER, 0x81A5 /* GL_DEPTH_COMPONENT16 */, (GLsizei)w, (GLsizei)h);
			p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, 0x8D00 /* GL_DEPTH_ATTACHMENT */, GL_RENDERBUFFER, rb);
			(void)p_glGetError();
		} else {
			p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
		}
	}
	int complete = !p_glCheckFramebufferStatus ||
		p_glCheckFramebufferStatus(GL_FRAMEBUFFER) == 0x8CD5 /* GL_FRAMEBUFFER_COMPLETE */;
	if (complete)
		clear_backing(fbo);
	end_transfer(&state);
	if (!complete) {
		nx2_gl_destroy_backing_fbo(fbo, tex, rb);
		return 0;
	}
	if (out_color_tex) *out_color_tex = tex;
	if (out_ds_rb) *out_ds_rb = rb;
	return fbo;
}

__attribute__((visibility("default")))
int nx2_gl_resize_backing_fbo(uint32_t fbo, uint32_t color_tex, uint32_t ds_rb, uint32_t w, uint32_t h)
{
	if (!color_tex || !p_glBindTexture || !p_glTexImage2D) return -1;
	if (!w) w = 1;
	if (!h) h = 1;
	struct transfer_state state;
	if (begin_transfer(&state, w, h))
		return -1;
	p_glBindTexture(GL_TEXTURE_2D, color_tex);
	p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	if (ds_rb && p_glBindRenderbuffer && p_glRenderbufferStorage) {
		p_glBindRenderbuffer(GL_RENDERBUFFER, ds_rb);
		p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
	}
	int rc = p_glGetError() ? -1 : 0;
	if (!rc)
		clear_backing(fbo);
	end_transfer(&state);
	return rc;
}

__attribute__((visibility("default")))
void nx2_gl_destroy_backing_fbo(uint32_t fbo, uint32_t color_tex, uint32_t ds_rb)
{
	if (fbo && p_glDeleteFramebuffers)
		p_glDeleteFramebuffers(1, &fbo);
	if (color_tex && p_glDeleteTextures)
		p_glDeleteTextures(1, &color_tex);
	if (ds_rb && p_glDeleteRenderbuffers)
		p_glDeleteRenderbuffers(1, &ds_rb);
}

/* ---- Intercepted GLES2/GLES3 entrypoints ---- */
/* Don't orphan a pending frame if a transfer failed. */
static int flush_before_change(void)
{
	if (!nx2_gl_sync_dmabufs())
		return 0;
	save_error(GL_INVALID_OPERATION);
	return -1;
}

__attribute__((visibility("default")))
void glBindFramebuffer(GLenum target, GLuint framebuffer)
{
	if (target != GL_READ_FRAMEBUFFER && current && current->dirty &&
	    binding(GL_FRAMEBUFFER_BINDING) != (framebuffer ? framebuffer : current->default_fbo) &&
	    flush_before_change())
		return;
	if (p_glBindFramebuffer)
		p_glBindFramebuffer(target, !framebuffer && current ? current->default_fbo : framebuffer);
}

__attribute__((visibility("default")))
void glGetIntegerv(GLenum pname, GLint *data)
{
	if (!data)
		return;
	if (p_glGetIntegerv)
		p_glGetIntegerv(pname, data);
	if (pname == GL_NUM_EXTENSIONS && p_glGetStringi) {
		int n = *data;
		int has_img = 0;
		for (int i = 0; i < n; i++) {
			const char *e = (const char *)p_glGetStringi(GL_EXTENSIONS, (GLuint)i);
			if (e && !strcmp(e, "GL_OES_EGL_image")) {
				has_img = 1;
				break;
			}
		}
		if (!has_img)
			*data = n + 1;
	}
	if (current && current->default_fbo &&
	    (pname == GL_FRAMEBUFFER_BINDING || pname == GL_READ_FRAMEBUFFER_BINDING) &&
	    (GLuint)(*data) == current->default_fbo) {
		*data = 0;
	}
	if ((pname == GL_DRAW_BUFFER || pname == GL_DRAW_BUFFER0 || pname == GL_READ_BUFFER) &&
	    *data == GL_COLOR_ATTACHMENT0 && on_window(pname == GL_READ_BUFFER ? GL_READ_FRAMEBUFFER : GL_FRAMEBUFFER))
		*data = GL_BACK;
}

/* ---- the window's buffers by their own names ----
 * A window is a frame buffer object here (default_fbo). Programs know its
 * parts as GL_BACK, GL_DEPTH ..., names that an object does not have: the
 * driver refused these calls. Most programs never look at the error, but
 * libplacebo does and gave up on its textures (mpv showed nothing). */
static int on_window(GLenum target)
{
	return current && current->default_fbo &&
	       binding(target == GL_READ_FRAMEBUFFER ? GL_READ_FRAMEBUFFER_BINDING : GL_FRAMEBUFFER_BINDING) ==
	       current->default_fbo;
}

static GLenum part_of_object(GLenum name)
{
	switch (name) {
	case GL_FRONT_LEFT: case GL_BACK_LEFT: case GL_FRONT: case GL_BACK: case GL_LEFT: case GL_FRONT_AND_BACK:
	case GL_COLOR:
		return GL_COLOR_ATTACHMENT0;
	case GL_DEPTH:
		return GL_DEPTH_ATTACHMENT;
	case GL_STENCIL:
		return GL_STENCIL_ATTACHMENT;
	default:
		return name;
	}
}

/* the list with the names an object has; out has room for PARTS */
#define PARTS 16
static const GLenum *parts_of_object(GLenum target, GLsizei n, const GLenum *names, GLenum *out)
{
	if (!names || n <= 0 || n > PARTS || !on_window(target))
		return names;
	for (GLsizei i = 0; i < n; i++)
		out[i] = part_of_object(names[i]);
	return out;
}

__attribute__((visibility("default")))
void glDrawBuffers(GLsizei n, const GLenum *names)
{
	GLenum out[PARTS];
	if (!p_glDrawBuffers || (n > 0 && flush_before_change()))
		return;
	p_glDrawBuffers(n, parts_of_object(GL_FRAMEBUFFER, n, names, out));
}

static void glDrawBuffer_window(GLenum name)
{
	if (flush_before_change())
		return;
	p_glDrawBuffer(on_window(GL_FRAMEBUFFER) ? part_of_object(name) : name);
}

__attribute__((visibility("default")))
void glReadBuffer(GLenum name)
{
	if (p_glReadBuffer)
		p_glReadBuffer(on_window(GL_READ_FRAMEBUFFER) ? part_of_object(name) : name);
}

__attribute__((visibility("default")))
void glInvalidateFramebuffer(GLenum target, GLsizei n, const GLenum *names)
{
	GLenum out[PARTS];
	if (p_glInvalidateFramebuffer)
		p_glInvalidateFramebuffer(target, n, parts_of_object(target, n, names, out));
}

__attribute__((visibility("default")))
void glInvalidateSubFramebuffer(GLenum target, GLsizei n, const GLenum *names, GLint x, GLint y, GLsizei w, GLsizei h)
{
	GLenum out[PARTS];
	if (p_glInvalidateSubFramebuffer)
		p_glInvalidateSubFramebuffer(target, n, parts_of_object(target, n, names, out), x, y, w, h);
}

__attribute__((visibility("default")))
void glGetFramebufferAttachmentParameteriv(GLenum target, GLenum part, GLenum pname, GLint *data)
{
	if (!p_glGetFramebufferAttachmentParameteriv)
		return;
	if (data && on_window(target)) {
		GLint kind = 0;
		part = part_of_object(part);
		p_glGetFramebufferAttachmentParameteriv(target, part, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &kind);
		if (pname == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE || !kind) {
			*data = kind && pname == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE ? GL_FRAMEBUFFER_DEFAULT : 0;
			return;
		}
	}
	p_glGetFramebufferAttachmentParameteriv(target, part, pname, data);
}

#ifndef NX2_GL_HOST_TEST
/* The driver would call the program's function from the console's side, with
 * the wrong thread data and stack: that ends NX2PC. Its messages are only
 * for developers. */
static void no_debug_callback(const void *fn, const void *arg) { (void)fn; (void)arg; }
#endif

__attribute__((visibility("default")))
void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
{
	if (attachment == GL_COLOR_ATTACHMENT0 && flush_before_change())
		return;
	p_glFramebufferTexture2D(target, attachment, textarget, texture, level);
}

__attribute__((visibility("default")))
void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint renderbuffer)
{
	if (attachment == GL_COLOR_ATTACHMENT0 && flush_before_change())
		return;
	p_glFramebufferRenderbuffer(target, attachment, rbtarget, renderbuffer);
}

void glFramebufferTexture(GLenum target, GLenum attachment, GLuint texture, GLint level)
{
	if (attachment == GL_COLOR_ATTACHMENT0 && flush_before_change())
		return;
	p_glFramebufferTexture(target, attachment, texture, level);
}

void glFramebufferTextureLayer(GLenum target, GLenum attachment, GLuint texture, GLint level, GLint layer)
{
	if (attachment == GL_COLOR_ATTACHMENT0 && flush_before_change())
		return;
	p_glFramebufferTextureLayer(target, attachment, texture, level, layer);
}

__attribute__((visibility("default")))
void glDeleteFramebuffers(GLsizei n, const GLuint *names)
{
	if (flush_before_change())
		return;
	p_glDeleteFramebuffers(n, names);
	if (current && current->default_fbo) {
		if (!binding(GL_FRAMEBUFFER_BINDING))
			p_glBindFramebuffer(current->es3 ? GL_DRAW_FRAMEBUFFER : GL_FRAMEBUFFER, current->default_fbo);
		if (current->es3 && !binding(GL_READ_FRAMEBUFFER_BINDING))
			p_glBindFramebuffer(GL_READ_FRAMEBUFFER, current->default_fbo);
	}
}

static void forget_objects(int rb, GLsizei n, const GLuint *names)
{
	if (!current || !names)
		return;
	pthread_mutex_lock(&db_lock);
	for (GLsizei j = 0; j < n; ++j) {
		struct db_object **link = object_link(rb, names[j]);
		if (*link)
			remove_object(link);
	}
	pthread_mutex_unlock(&db_lock);
}

__attribute__((visibility("default")))
void glDeleteTextures(GLsizei n, const GLuint *names)
{
	if (flush_before_change())
		return;
	forget_objects(0, n, names);
	p_glDeleteTextures(n, names);
}

__attribute__((visibility("default")))
void glDeleteRenderbuffers(GLsizei n, const GLuint *names)
{
	if (flush_before_change())
		return;
	forget_objects(1, n, names);
	p_glDeleteRenderbuffers(n, names);
}

/* Application transfers keep their own pixel store semantics. Only the
 * bridge's internal transfers are normalized to tightly packed rows. */
void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height,
		  GLint border, GLenum format, GLenum type, const void *pixels)
{
	if (current && target == GL_TEXTURE_2D && !level) {
		if (flush_before_change())
			return;
		GLuint id = binding(GL_TEXTURE_BINDING_2D);
		forget_objects(0, 1, &id);
	}
	p_glTexImage2D(target, level, internal, width, height, border, format, type, pixels);
}

void glRenderbufferStorage(GLenum target, GLenum format, GLsizei width, GLsizei height)
{
	if (current && target == GL_RENDERBUFFER) {
		if (flush_before_change())
			return;
		GLuint id = binding(GL_RENDERBUFFER_BINDING);
		forget_objects(1, 1, &id);
	}
	p_glRenderbufferStorage(target, format, width, height);
}

static int upload_image(struct nx2_egl_image *i, GLuint id, int rb)
{
	uint32_t w = i->width, h = i->height;
	struct transfer_state state;
	if (!p_glTexImage2D || !p_glTexSubImage2D ||
	    (rb && (!current->es3 || !p_glBlitFramebuffer)) || begin_transfer(&state, w, h))
		return -1;
	GLuint tex = 0, fb[2] = {0};
	int rc = -1, swap = swap_rb_format(i->fourcc), opaque = (i->fourcc & 0xff) == 'X';
	if (!rb && current->es3 && (!swap || current->bgra_tex)) {
		/* Straight from the buffer, as KWin uploads wl_shm windows. The
		 * unused byte of the X formats reads as opaque by the swizzle. */
		p_glPixelStorei(GL_UNPACK_ROW_LENGTH, i->pitch / 4);
		p_glTexImage2D(GL_TEXTURE_2D, 0, swap ? GL_BGRA_EXT : GL_RGBA8, w, h, 0,
			       swap ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, i->vaddr);
		p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, opaque ? GL_ONE : GL_ALPHA);
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		if (!p_glGetError()) {
			rc = 0;
			goto out;
		}
	}
	uint8_t *pixels = scratch_buffer((size_t)w * h * 4);
	if (!pixels)
		goto out;
	nx2_copy_pixels(pixels, w * 4, i->vaddr, i->pitch, w, h, 0,
			swap, opaque);
	if (rb) {
		p_glGenTextures(1, &tex);
		if (!tex)
			goto out;
		p_glBindTexture(GL_TEXTURE_2D, tex);
	}
	p_glTexImage2D(GL_TEXTURE_2D, 0, current->es3 ? GL_RGBA8 : GL_RGBA, w, h, 0,
		       GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	if (p_glGetError())
		goto out;
	p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	if (rb) {
		/* Preserve pixels outside a later scissored draw on an imported RB. */
		p_glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
		p_glGenFramebuffers(2, fb);
		if (!fb[0] || !fb[1] || p_glGetError())
			goto out;
		p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[0]);
		p_glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
		p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb[1]);
		p_glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, id);
		if (p_glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
		    p_glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			goto out;
		p_glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	}
	rc = p_glGetError() ? -1 : 0;
out:
	if (fb[0] || fb[1])
		p_glDeleteFramebuffers(2, fb);
	if (tex)
		p_glDeleteTextures(1, &tex);
	end_transfer(&state);
	return rc;
}

static void import_image(void *ptr, int rb)
{
	if (!current || flush_before_change())
		return;
	GLuint id = binding(rb ? GL_RENDERBUFFER_BINDING : GL_TEXTURE_BINDING_2D);
	pthread_mutex_lock(&db_lock);
	struct nx2_egl_image *i = images;
	while (i && i != ptr)
		i = i->next;
	if (!id || !i || i->magic != NX2_EGL_IMG_MAGIC) {
		save_error(GL_INVALID_OPERATION);
		goto out;
	}
	struct db_object **link = object_link(rb, id);
	struct db_object *obj = calloc(1, sizeof(*obj));
	if (!obj || i->refs == UINT_MAX) {
		free(obj);
		save_error(GL_OUT_OF_MEMORY);
		goto out;
	}
	int failed = upload_image(i, id, rb);
	if (*link)
		remove_object(link);
	if (failed) {
		free(obj);
		save_error(GL_INVALID_OPERATION);
		goto out;
	}
	++i->refs;
	*obj = (struct db_object){ .next = *link, .id = id, .rb = rb, .image = i };
	*link = obj;
out:
	pthread_mutex_unlock(&db_lock);
}

__attribute__((visibility("default")))
void glEGLImageTargetTexture2DOES(GLenum target, void *image)
{
	if (target == GL_TEXTURE_2D)
		import_image(image, 0);
	else
		save_error(GL_INVALID_ENUM);
}

__attribute__((visibility("default")))
void glEGLImageTargetRenderbufferStorageOES(GLenum target, void *image)
{
	if (target == GL_RENDERBUFFER)
		import_image(image, 1);
	else
		save_error(GL_INVALID_ENUM);
}

#define CLEAR_BUFFER(suffix, type) \
	void glClearBuffer##suffix(GLenum buffer, GLint index, const type *value) \
	{ \
		if (buffer == GL_COLOR && index == 0) \
			mark_draw_fbo_dirty(); \
		p_glClearBuffer##suffix(buffer, index, value); \
	}
CLEAR_BUFFER(iv, GLint)
CLEAR_BUFFER(uiv, GLuint)
CLEAR_BUFFER(fv, GLfloat)
#undef CLEAR_BUFFER

__attribute__((visibility("default")))
void glClear(GLbitfield mask)
{
	if (mask & GL_COLOR_BUFFER_BIT)
		mark_draw_fbo_dirty();
	if (p_glClear)
		p_glClear(mask);
}

__attribute__((visibility("default")))
void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
	mark_draw_fbo_dirty();
	if (p_glDrawArrays)
		p_glDrawArrays(mode, first, count);
}

__attribute__((visibility("default")))
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
	mark_draw_fbo_dirty();
	if (p_glDrawElements)
		p_glDrawElements(mode, count, type, indices);
}

__attribute__((visibility("default")))
void glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void *indices)
{
	mark_draw_fbo_dirty();
	if (p_glDrawRangeElements)
		p_glDrawRangeElements(mode, start, end, count, type, indices);
}

__attribute__((visibility("default")))
void glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei primcount)
{
	mark_draw_fbo_dirty();
	if (p_glDrawArraysInstanced)
		p_glDrawArraysInstanced(mode, first, count, primcount);
}

__attribute__((visibility("default")))
void glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void *indices, GLsizei primcount)
{
	mark_draw_fbo_dirty();
	if (p_glDrawElementsInstanced)
		p_glDrawElementsInstanced(mode, count, type, indices, primcount);
}

/* KWin draws quads through glDrawElementsBaseVertex, Qt's RHI uses the
 * BaseVertex/BaseInstance/Indirect calls. Passed on directly they left an
 * imported buffer marked as unchanged, so its pixels were not written back. */
void glDrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices, GLint base)
{
	mark_draw_fbo_dirty();
	p_glDrawElementsBaseVertex(mode, count, type, indices, base);
}

void glDrawRangeElementsBaseVertex(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type,
				   const void *indices, GLint base)
{
	mark_draw_fbo_dirty();
	p_glDrawRangeElementsBaseVertex(mode, start, end, count, type, indices, base);
}

void glDrawElementsInstancedBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices,
				       GLsizei primcount, GLint base)
{
	mark_draw_fbo_dirty();
	p_glDrawElementsInstancedBaseVertex(mode, count, type, indices, primcount, base);
}

void glDrawArraysInstancedBaseInstance(GLenum mode, GLint first, GLsizei count, GLsizei primcount, GLuint instance)
{
	mark_draw_fbo_dirty();
	p_glDrawArraysInstancedBaseInstance(mode, first, count, primcount, instance);
}

void glDrawElementsInstancedBaseInstance(GLenum mode, GLsizei count, GLenum type, const void *indices,
					 GLsizei primcount, GLuint instance)
{
	mark_draw_fbo_dirty();
	p_glDrawElementsInstancedBaseInstance(mode, count, type, indices, primcount, instance);
}

void glDrawElementsInstancedBaseVertexBaseInstance(GLenum mode, GLsizei count, GLenum type, const void *indices,
						   GLsizei primcount, GLint base, GLuint instance)
{
	mark_draw_fbo_dirty();
	p_glDrawElementsInstancedBaseVertexBaseInstance(mode, count, type, indices, primcount, base, instance);
}

void glDrawArraysIndirect(GLenum mode, const void *indirect)
{
	mark_draw_fbo_dirty();
	p_glDrawArraysIndirect(mode, indirect);
}

void glDrawElementsIndirect(GLenum mode, GLenum type, const void *indirect)
{
	mark_draw_fbo_dirty();
	p_glDrawElementsIndirect(mode, type, indirect);
}

void glMultiDrawArrays(GLenum mode, const GLint *first, const GLsizei *count, GLsizei n)
{
	mark_draw_fbo_dirty();
	p_glMultiDrawArrays(mode, first, count, n);
}

void glMultiDrawElements(GLenum mode, const GLsizei *count, GLenum type, const void *const *indices, GLsizei n)
{
	mark_draw_fbo_dirty();
	p_glMultiDrawElements(mode, count, type, indices, n);
}

void glMultiDrawElementsBaseVertex(GLenum mode, const GLsizei *count, GLenum type, const void *const *indices,
				   GLsizei n, const GLint *base)
{
	mark_draw_fbo_dirty();
	p_glMultiDrawElementsBaseVertex(mode, count, type, indices, n, base);
}

/* name (with the usual extension suffixes) -> wrapper, if the host has it */
static void *draw_wrapper(const char *name)
{
	const struct { const char *name; void *host, *wrapper; } calls[] = {
#define DRAW(fn) { #fn, (void *)p_##fn, (void *)fn }
		DRAW(glDrawArraysInstanced), DRAW(glDrawElementsInstanced),
		DRAW(glDrawElementsBaseVertex), DRAW(glDrawRangeElementsBaseVertex),
		DRAW(glDrawElementsInstancedBaseVertex), DRAW(glDrawArraysInstancedBaseInstance),
		DRAW(glDrawElementsInstancedBaseInstance), DRAW(glDrawElementsInstancedBaseVertexBaseInstance),
		DRAW(glDrawArraysIndirect), DRAW(glDrawElementsIndirect), DRAW(glMultiDrawArrays),
		DRAW(glMultiDrawElements), DRAW(glMultiDrawElementsBaseVertex),
#undef DRAW
	};
	static const char *const suffix[] = { "", "EXT", "OES", "ANGLE", "NV" };
	for (size_t i = 0; i < sizeof(calls) / sizeof(*calls); i++) {
		size_t n = strlen(calls[i].name);
		if (strncmp(name, calls[i].name, n))
			continue;
		for (size_t k = 0; k < sizeof(suffix) / sizeof(*suffix); k++)
			if (!strcmp(name + n, suffix[k]))
				return calls[i].host ? calls[i].wrapper : NULL;
	}
	return NULL;
}

__attribute__((visibility("default")))
void glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1,
		       GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter)
{
	if (mask & GL_COLOR_BUFFER_BIT)
		mark_draw_fbo_dirty();
	if (p_glBlitFramebuffer)
		p_glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
}

__attribute__((visibility("default")))
void glFlush(void)
{
	if (p_glFlush)
		p_glFlush();
	(void)flush_before_change();
}

__attribute__((visibility("default")))
void glFinish(void)
{
	if (p_glFinish)
		p_glFinish();
	(void)flush_before_change();
}

__attribute__((visibility("default")))
const GLubyte *glGetString(GLenum name)
{
	if (!p_glGetString)
		return NULL;
	const GLubyte *s = p_glGetString(name);
	if (current && name == GL_EXTENSIONS && s) {
		const char *match = strstr((const char *)s, "GL_OES_EGL_image");
		if (match && (match[16] == 0 || match[16] == ' '))
			return s;
		if (!current->extensions && asprintf(&current->extensions, "%s GL_OES_EGL_image", s) < 0)
			current->extensions = NULL;
		if (current->extensions)
			return (const GLubyte *)current->extensions;
	}
	return s;
}

__attribute__((visibility("default")))
const GLubyte *glGetStringi(GLenum name, GLuint index)
{
	if (!p_glGetStringi)
		return NULL;
	if (name == GL_EXTENSIONS && p_glGetIntegerv) {
		GLint n = 0;
		p_glGetIntegerv(GL_NUM_EXTENSIONS, &n);
		if (n >= 0 && index == (GLuint)n) {
			GLint total = 0;
			glGetIntegerv(GL_NUM_EXTENSIONS, &total);
			if (total > n)
				return (const GLubyte *)"GL_OES_EGL_image";
		}
	}
	return p_glGetStringi(name, index);
}

#ifndef NX2_GL_HOST_TEST
/* Dynamic entrypoint lookup used by libEGL.so.1's eglGetProcAddress */
__attribute__((visibility("default")))
void *nx2_gl_get_proc(const char *name)
{
	if (!name || !*name)
		return NULL;
	if (nx2_gl_bridge_init() != 0)
		return NULL;
	/* Extension aliases must use the same synchronization boundaries. */
	if (!strcmp(name, "glBindFramebufferOES") || !strcmp(name, "glBindFramebufferEXT"))
		return (void *)glBindFramebuffer;
	if (!strcmp(name, "glFramebufferTexture2DOES") || !strcmp(name, "glFramebufferTexture2DEXT"))
		return (void *)glFramebufferTexture2D;
	if (!strcmp(name, "glFramebufferRenderbufferOES") || !strcmp(name, "glFramebufferRenderbufferEXT"))
		return (void *)glFramebufferRenderbuffer;
	if (!strcmp(name, "glDeleteFramebuffersOES") || !strcmp(name, "glDeleteFramebuffersEXT"))
		return (void *)glDeleteFramebuffers;
	if (!strcmp(name, "glDeleteRenderbuffersOES") || !strcmp(name, "glDeleteRenderbuffersEXT"))
		return (void *)glDeleteRenderbuffers;
	/* Always return intercepted wrappers for tracked functions */
	if (!strcmp(name, "glTexImage2D")) return (void *)glTexImage2D;
	if (!strcmp(name, "glRenderbufferStorage")) return (void *)glRenderbufferStorage;
	if (!strcmp(name, "glGetError")) return (void *)glGetError;
	if (!strcmp(name, "glFramebufferTexture")) return (void *)glFramebufferTexture;
	if (!strcmp(name, "glFramebufferTextureLayer")) return (void *)glFramebufferTextureLayer;
	if (!strcmp(name, "glClearBufferiv")) return (void *)glClearBufferiv;
	if (!strcmp(name, "glClearBufferuiv")) return (void *)glClearBufferuiv;
	if (!strcmp(name, "glClearBufferfv")) return (void *)glClearBufferfv;
	if (!strcmp(name, "glBindFramebuffer")) return (void *)glBindFramebuffer;
	if (!strcmp(name, "glDrawBuffers") || !strcmp(name, "glDrawBuffersARB") || !strcmp(name, "glDrawBuffersEXT") ||
	    !strcmp(name, "glDrawBuffersATI") || !strcmp(name, "glDrawBuffersNV")) return (void *)glDrawBuffers;
	if (!strcmp(name, "glDrawBuffer")) return p_glDrawBuffer ? (void *)glDrawBuffer_window : NULL;
	if (!strcmp(name, "glReadBuffer") || !strcmp(name, "glReadBufferNV")) return (void *)glReadBuffer;
	if (!strcmp(name, "glInvalidateFramebuffer") || !strcmp(name, "glDiscardFramebufferEXT")) return (void *)glInvalidateFramebuffer;
	if (!strcmp(name, "glInvalidateSubFramebuffer")) return (void *)glInvalidateSubFramebuffer;
	if (!strcmp(name, "glGetFramebufferAttachmentParameteriv") || !strcmp(name, "glGetFramebufferAttachmentParameterivEXT") ||
	    !strcmp(name, "glGetFramebufferAttachmentParameterivOES")) return (void *)glGetFramebufferAttachmentParameteriv;
	if (!strncmp(name, "glDebugMessageCallback", 22)) return (void *)no_debug_callback;
	if (!strcmp(name, "glGetIntegerv")) return (void *)glGetIntegerv;
	if (!strcmp(name, "glFramebufferTexture2D")) return (void *)glFramebufferTexture2D;
	if (!strcmp(name, "glFramebufferRenderbuffer")) return (void *)glFramebufferRenderbuffer;
	if (!strcmp(name, "glDeleteFramebuffers")) return (void *)glDeleteFramebuffers;
	if (!strcmp(name, "glDeleteTextures")) return (void *)glDeleteTextures;
	if (!strcmp(name, "glDeleteRenderbuffers")) return (void *)glDeleteRenderbuffers;
	if (!strcmp(name, "glEGLImageTargetTexture2DOES")) return (void *)glEGLImageTargetTexture2DOES;
	if (!strcmp(name, "glEGLImageTargetRenderbufferStorageOES")) return (void *)glEGLImageTargetRenderbufferStorageOES;
	if (!strcmp(name, "glClear")) return (void *)glClear;
	if (!strcmp(name, "glDrawArrays")) return (void *)glDrawArrays;
	if (!strcmp(name, "glDrawElements")) return (void *)glDrawElements;
	if (!strcmp(name, "glDrawRangeElements")) return (void *)glDrawRangeElements;
	void *draw = draw_wrapper(name);
	if (draw)
		return draw;
	if (!strcmp(name, "glBlitFramebuffer")) return (void *)glBlitFramebuffer;
	if (!strcmp(name, "glFlush")) return (void *)glFlush;
	if (!strcmp(name, "glFinish")) return (void *)glFinish;
	if (!strcmp(name, "glGetString")) return (void *)glGetString;
	if (!strcmp(name, "glGetStringi")) return (void *)glGetStringi;
	void *hf = nx2_gl_host_sym(name);
	return hf ? nx2_gl_wrap_host_fn(hf) : NULL;
}
#endif
