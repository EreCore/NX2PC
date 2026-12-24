// SPDX-License-Identifier: GPL-2.0
/*
 * nx2drm - the display of NX2Linux as a KMS device (/dev/dri/card0) for
 * KWin and Mesa (kms_swrast). One CRTC with a primary and a 64x64 cursor
 * plane (KWin treats a failing cursor as a failed output), one 1280x720
 * mode, linear XRGB/ARGB8888 buffers from the DMA GEM helpers. LKL has no MMU, so the
 * buffers are mapped by address (drm_gem_dma_get_unmapped_area) and the
 * kernel, the guest programs and the host all see the same memory: on every
 * commit the host is told which buffers to show (nx2_drm_scanout and
 * nx2_drm_cursor, in NX2Linux's host code; the host draws the cursor over
 * the picture). The host interrupts at every refresh of the real screen: that
 * is the vblank, and page-flip events wait for it. Compositors time their
 * frames by it - with events sent at once KWin ran at 47 to 66 pictures per
 * second against a screen of 60 (hardware session 50).
 * The primary plane may be smaller than the mode and placed anywhere (the
 * host shows black around it): KWin 6.8 puts the cursor alone on the primary
 * plane while the scene is empty, and a driver that demands a full-screen
 * primary plane makes its modeset fail (KWin then retries for seconds).
 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>

#include <drm/drm_atomic.h>
#include <drm/drm_color_mgmt.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_rect.h>
#include <drm/drm_crtc.h>
#include <drm/drm_encoder.h>
#include <drm/drm_plane.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>
#include <asm/irq.h>

#define NX2DRM_W 1280
#define NX2DRM_H 720

/* host side (NX2Linux kernel/lkl_host.c); vaddr NULL: nothing to show */
void nx2_drm_scanout(const void *vaddr, unsigned int pitch, unsigned int width, unsigned int height,
		     unsigned int fourcc, int x, int y);
void nx2_drm_cursor(const void *vaddr, unsigned int pitch, unsigned int width, unsigned int height, int x, int y);
/* the interrupt the host shall raise at every refresh; on: wanted now */
void nx2_drm_vblank_source(int irq, int on);

/* LKL's architecture DMA ops serve PCI devices only (they take the PCI
 * host's sysdata). The display's buffers come from the host instead
 * (nx2_drm_host_alloc: zeroed memory outside the kernel's own memory, in the
 * one address space kernel, programs and host share), so 3.6 MB buffers
 * neither need contiguous kernel pages nor shrink the kernel's memory. The
 * address is also the "bus" address. */
void *nx2_drm_host_alloc(unsigned long size);
void nx2_drm_host_free(void *p, unsigned long size);

static void *nx2drm_dma_alloc(struct device *dev, size_t size, dma_addr_t *handle, gfp_t gfp,
			      unsigned long attrs)
{
	void *v = nx2_drm_host_alloc(size);

	*handle = v ? (dma_addr_t)(uintptr_t)v : DMA_MAPPING_ERROR;
	return v;
}

static void nx2drm_dma_free(struct device *dev, size_t size, void *vaddr, dma_addr_t handle,
			    unsigned long attrs)
{
	nx2_drm_host_free(vaddr, size);
}

static const struct dma_map_ops nx2drm_dma_ops = {
	.alloc = nx2drm_dma_alloc,
	.free = nx2drm_dma_free,
};

struct nx2drm {
	struct drm_device drm;
	struct drm_plane primary, cursor;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector conn;
	int irq;
};

static const u32 nx2drm_formats[] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888 };
static const u32 nx2drm_cursor_formats[] = { DRM_FORMAT_ARGB8888 };

/* 720p60 of CEA-861: exactly 60.000 Hz, as the screen (CVT makes 59.86) */
static const struct drm_display_mode nx2drm_mode = {
	DRM_MODE("1280x720", DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED, 74250, NX2DRM_W, 1390, 1430, 1650, 0,
		 NX2DRM_H, 725, 730, 750, 0, DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC)
};

static int nx2drm_get_modes(struct drm_connector *c)
{
	struct drm_display_mode *m = drm_mode_duplicate(c->dev, &nx2drm_mode);

	if (!m)
		return 0;
	drm_mode_probed_add(c, m);
	c->display_info.width_mm = 155;   /* the Switch 2 panel, ~7.9" 16:9 */
	c->display_info.height_mm = 87;
	return 1;
}

static const struct drm_connector_helper_funcs nx2drm_conn_helper = {
	.get_modes = nx2drm_get_modes,
};

static const struct drm_connector_funcs nx2drm_conn_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/* ---- planes ---- */
static int nx2drm_plane_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *cs;

	if (!ps->crtc)
		return 0;
	cs = drm_atomic_get_new_crtc_state(state, ps->crtc);
	if (IS_ERR(cs))
		return PTR_ERR(cs);
	if (plane->type == DRM_PLANE_TYPE_CURSOR && ps->fb &&
	    (ps->fb->width > 64 || ps->fb->height > 64))
		return -EINVAL;
	/* both planes can be positioned (see above); no scaling */
	return drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING, true, true);
}

static void nx2drm_plane_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
	/* shown in the CRTC's flush, all planes of a commit together */
}

static const struct drm_plane_helper_funcs nx2drm_plane_helper = {
	.atomic_check = nx2drm_plane_check,
	.atomic_update = nx2drm_plane_update,
};

static const struct drm_plane_funcs nx2drm_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

/* ---- CRTC: tells the host what to show and sends the flip event ---- */
static const void *nx2drm_fb_vaddr(struct drm_framebuffer *fb)
{
	struct drm_gem_dma_object *o = drm_fb_dma_get_gem_obj(fb, 0);

	return (const u8 *)o->vaddr + fb->offsets[0];
}

/* the visible part of a plane (src/dst after clipping, no scaling) */
static const void *nx2drm_src_vaddr(const struct drm_plane_state *ps)
{
	return (const u8 *)nx2drm_fb_vaddr(ps->fb) + (size_t)(ps->src.y1 >> 16) * ps->fb->pitches[0] +
	       (size_t)(ps->src.x1 >> 16) * 4;
}

static void nx2drm_show(struct nx2drm *p)
{
	struct drm_plane_state *ps = p->primary.state, *cur = p->cursor.state;
	bool on = p->crtc.state && p->crtc.state->active;

	if (on && ps && ps->fb && ps->visible)
		nx2_drm_scanout(nx2drm_src_vaddr(ps), ps->fb->pitches[0], drm_rect_width(&ps->dst),
				drm_rect_height(&ps->dst), ps->fb->format->format, ps->dst.x1, ps->dst.y1);
	else
		nx2_drm_scanout(NULL, 0, 0, 0, 0, 0, 0);
	if (on && cur && cur->fb && cur->visible)
		nx2_drm_cursor(nx2drm_fb_vaddr(cur->fb), cur->fb->pitches[0], cur->crtc_w, cur->crtc_h, cur->crtc_x,
			       cur->crtc_y);
	else
		nx2_drm_cursor(NULL, 0, 0, 0, 0, 0);
}

static void nx2drm_send_event(struct drm_crtc *crtc)
{
	struct drm_pending_vblank_event *ev = crtc->state ? crtc->state->event : NULL;

	if (!ev)
		return;
	crtc->state->event = NULL;
	spin_lock_irq(&crtc->dev->event_lock);
	/* no vblank while the CRTC is off: then at once */
	if (!drm_crtc_vblank_get(crtc))
		drm_crtc_arm_vblank_event(crtc, ev);
	else
		drm_crtc_send_vblank_event(crtc, ev);
	spin_unlock_irq(&crtc->dev->event_lock);
}

static irqreturn_t nx2drm_refresh(int irq, void *data)
{
	struct nx2drm *p = data;

	drm_crtc_handle_vblank(&p->crtc);
	return IRQ_HANDLED;
}

static int nx2drm_enable_vblank(struct drm_crtc *crtc)
{
	nx2_drm_vblank_source(container_of(crtc, struct nx2drm, crtc)->irq, 1);
	return 0;
}

static void nx2drm_disable_vblank(struct drm_crtc *crtc)
{
	nx2_drm_vblank_source(container_of(crtc, struct nx2drm, crtc)->irq, 0);
}

static void nx2drm_crtc_flush(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	nx2drm_show(container_of(crtc, struct nx2drm, crtc));
	nx2drm_send_event(crtc);
}

static void nx2drm_crtc_enable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	drm_crtc_vblank_on(crtc);
}

static void nx2drm_crtc_disable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	nx2_drm_scanout(NULL, 0, 0, 0, 0, 0, 0);
	nx2_drm_cursor(NULL, 0, 0, 0, 0, 0);
	drm_crtc_vblank_off(crtc);
	nx2drm_send_event(crtc);
}

static const struct drm_crtc_helper_funcs nx2drm_crtc_helper = {
	.atomic_check = drm_crtc_helper_atomic_check,
	.atomic_flush = nx2drm_crtc_flush,
	.atomic_enable = nx2drm_crtc_enable,
	.atomic_disable = nx2drm_crtc_disable,
};

static const struct drm_crtc_funcs nx2drm_crtc_funcs = {
	.reset = drm_atomic_helper_crtc_reset,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank = nx2drm_enable_vblank,
	.disable_vblank = nx2drm_disable_vblank,
};

static const struct drm_mode_config_funcs nx2drm_mode_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

DEFINE_DRM_GEM_DMA_FOPS(nx2drm_fops);

static const struct drm_driver nx2drm_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.name = "nx2drm",
	.desc = "NX2Linux display",
	.major = 1,
	.minor = 0,
	.fops = &nx2drm_fops,
	DRM_GEM_DMA_DRIVER_OPS,
};

static int nx2drm_probe(struct platform_device *pdev)
{
	struct nx2drm *p;
	struct drm_device *drm;
	int ret;

	set_dma_ops(&pdev->dev, &nx2drm_dma_ops);
	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;
	p = devm_drm_dev_alloc(&pdev->dev, &nx2drm_driver, struct nx2drm, drm);
	if (IS_ERR(p))
		return PTR_ERR(p);
	drm = &p->drm;
	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.min_width = 1;
	drm->mode_config.min_height = 1;
	drm->mode_config.max_width = 4096;
	drm->mode_config.max_height = 4096;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.funcs = &nx2drm_mode_funcs;

	drm->mode_config.cursor_width = 64;
	drm->mode_config.cursor_height = 64;

	ret = drm_universal_plane_init(drm, &p->primary, 1, &nx2drm_plane_funcs, nx2drm_formats,
				       ARRAY_SIZE(nx2drm_formats), NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&p->primary, &nx2drm_plane_helper);
	ret = drm_universal_plane_init(drm, &p->cursor, 1, &nx2drm_plane_funcs, nx2drm_cursor_formats,
				       ARRAY_SIZE(nx2drm_cursor_formats), NULL, DRM_PLANE_TYPE_CURSOR, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&p->cursor, &nx2drm_plane_helper);
	ret = drm_crtc_init_with_planes(drm, &p->crtc, &p->primary, &p->cursor, &nx2drm_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&p->crtc, &nx2drm_crtc_helper);
	/* a gamma table, as KWin sets one (legacy: through GAMMA_LUT); the
	 * host shows the picture unchanged, like a linear table */
	ret = drm_mode_crtc_set_gamma_size(&p->crtc, 256);
	if (ret)
		return ret;
	drm_crtc_enable_color_mgmt(&p->crtc, 0, false, 256);
	ret = drm_simple_encoder_init(drm, &p->encoder, DRM_MODE_ENCODER_VIRTUAL);
	if (ret)
		return ret;
	p->encoder.possible_crtcs = 1;
	drm_connector_helper_add(&p->conn, &nx2drm_conn_helper);
	ret = drm_connector_init(drm, &p->conn, &nx2drm_conn_funcs, DRM_MODE_CONNECTOR_VIRTUAL);
	if (ret)
		return ret;
	ret = drm_connector_attach_encoder(&p->conn, &p->encoder);
	if (ret)
		return ret;
	p->irq = lkl_get_free_irq("nx2drm");
	if (p->irq < 0)
		return p->irq;
	ret = devm_request_irq(&pdev->dev, p->irq, nx2drm_refresh, IRQF_NOBALANCING, "nx2drm", p);
	if (!ret)
		ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;
	drm_mode_config_reset(drm);
	ret = drm_dev_register(drm, 0);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, drm);
	drm_info(drm, "nx2drm: %dx%d display for NX2Linux\n", NX2DRM_W, NX2DRM_H);
	return 0;
}

static void nx2drm_remove(struct platform_device *pdev)
{
	struct drm_device *drm = platform_get_drvdata(pdev);

	drm_dev_unplug(drm);
	drm_atomic_helper_shutdown(drm);
}

static struct platform_driver nx2drm_platform = {
	.probe = nx2drm_probe,
	.remove = nx2drm_remove,
	.driver = { .name = "nx2drm" },
};

static int __init nx2drm_init(void)
{
	struct platform_device *pdev;
	int ret = platform_driver_register(&nx2drm_platform);

	if (ret)
		return ret;
	pdev = platform_device_register_simple("nx2drm", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		platform_driver_unregister(&nx2drm_platform);
		return PTR_ERR(pdev);
	}
	return 0;
}
module_init(nx2drm_init);

MODULE_DESCRIPTION("NX2Linux display (KMS)");
MODULE_LICENSE("GPL");
