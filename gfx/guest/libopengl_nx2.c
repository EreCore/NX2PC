/* SPDX-License-Identifier: GPL-2.0-or-later
 * libOpenGL.so.0 - Thin ABI shim linking libGLESv2.so.2 so Qt6 (libQt6Gui,
 * libQt6OpenGL, libqt-plugin-wayland-egl) resolves all GL symbols through
 * NX2Linux's native Switch 2 OunceVK-GL bridge without loading Arch's
 * libGLdispatch / libgallium / libLLVM.
 */
#include "nx2_gpu_bridge.h"

/* Ensure libGLESv2.so.2 is always pulled in as DT_NEEDED by the linker. */
__attribute__((constructor))
static void nx2_opengl_shim_init(void)
{
	(void)nx2_gl_bridge_init();
}
