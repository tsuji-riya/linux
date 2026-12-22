// SPDX-License-Identifier: GPL-2.0-only
/*
 * HiSilicon Hi3798CV200 display processor (VDP): graphics layer 0 on display
 * channel 0, which feeds the HDMI transmitter.
 *
 * The register layout comes from observing the hardware and the stock firmware;
 * there is no public documentation.
 *
 * shortcut: the display channel, pixel PLL and HDMI transmitter keep the 1080p
 * mode the previous OS set up, so there is one mode, no EDID, no hotplug, and
 * "off" is a black picture. Mode setting needs the PLL and the HDMI PHY.
 */
#include <linux/aperture.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#define VDP_INT_STATUS		0x0008	/* write 1 to clear */
#define VDP_INT_MASK		0x000c	/* 1 = enabled */
#define  VDP_INT_LINE2		BIT(1)	/* DHD0 reached DHD_LINE_THD line 2 */

#define GFX_CTRL		0x7000
#define  GFX_CTRL_EN		BIT(31)
#define  GFX_CTRL_DECOMPRESS	BIT(25)
#define  GFX_CTRL_FMT		GENMASK(7, 0)
#define  GFX_FMT_XRGB8888	0x60
#define GFX_UPDATE		0x7004	/* 1 = take the new settings at the next frame */
#define GFX_ADDR		0x7010
#define GFX_STRIDE		0x701c
#define  GFX_STRIDE_16B		GENMASK(15, 0)
#define GFX_SMMU		0x7028
#define  GFX_SMMU_BYPASS	GENMASK(1, 0)

#define DHD_CTRL		0xc000
#define  DHD_CTRL_EN		BIT(31)
#define  DHD_CTRL_PROGRESSIVE	BIT(4)
#define  DHD_CTRL_UPDATE	BIT(0)
/* all of these hold the value minus one; back porches include the sync pulse */
#define DHD_VSYNC		0xc004
#define  DHD_VACT		GENMASK(11, 0)
#define  DHD_VBB		GENMASK(21, 12)
#define  DHD_VFB		GENMASK(31, 22)
#define DHD_HSYNC1		0xc008
#define  DHD_HACT		GENMASK(15, 0)
#define  DHD_HBB		GENMASK(31, 16)
#define DHD_HSYNC2		0xc00c
#define  DHD_HFB		GENMASK(15, 0)
#define DHD_PWIDTH		0xc014
#define  DHD_HPW		GENMASK(15, 0)
#define  DHD_VPW		GENMASK(23, 16)
#define DHD_LINE_THD		0xc01c
#define  DHD_LINE_THD2		GENMASK(28, 16)
#define DHD_STATE		0xc0f0
#define  DHD_STATE_LINE		GENMASK(15, 3)	/* 0 = first line of the vsync pulse */

struct vdp {
	struct drm_device drm;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	struct drm_connector connector;
	struct drm_display_mode mode;
	void __iomem *base;
	u32 vblank_line;
};

#define to_vdp(d) container_of(d, struct vdp, drm)

static void vdp_rmw(struct vdp *vdp, u32 reg, u32 mask, u32 val)
{
	writel((readl(vdp->base + reg) & ~mask) | val, vdp->base + reg);
}

/* plane */

static int vdp_plane_atomic_check(struct drm_plane *plane, struct drm_atomic_commit *state)
{
	struct drm_plane_state *new = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	int ret;

	if (!new->crtc)
		return 0;

	crtc_state = drm_atomic_get_new_crtc_state(state, new->crtc);
	ret = drm_atomic_helper_check_plane_state(new, crtc_state, DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING, false, true);
	if (ret || !new->visible)
		return ret;

	/* the layer takes multiples of 16 bytes */
	if (!IS_ALIGNED(new->fb->pitches[0], 16) ||
	    !IS_ALIGNED(drm_fb_dma_get_gem_addr(new->fb, new, 0), 16))
		return -EINVAL;
	return 0;
}

/* The layer only looks at these after GFX_UPDATE, written in vdp_crtc_atomic_flush() */
static void vdp_plane_atomic_update(struct drm_plane *plane, struct drm_atomic_commit *state)
{
	struct drm_plane_state *new = drm_atomic_get_new_plane_state(state, plane);
	struct vdp *vdp = to_vdp(plane->dev);

	if (!new->visible) {
		vdp_rmw(vdp, GFX_CTRL, GFX_CTRL_EN, 0);
		return;
	}
	writel(drm_fb_dma_get_gem_addr(new->fb, new, 0), vdp->base + GFX_ADDR);
	vdp_rmw(vdp, GFX_STRIDE, GFX_STRIDE_16B, new->fb->pitches[0] / 16);
	vdp_rmw(vdp, GFX_SMMU, 0, GFX_SMMU_BYPASS);
	/* Nothing is below this layer: ignoring premultiplied alpha is blending over black */
	vdp_rmw(vdp, GFX_CTRL, GFX_CTRL_DECOMPRESS | GFX_CTRL_FMT, GFX_CTRL_EN | GFX_FMT_XRGB8888);
}

static void vdp_plane_atomic_disable(struct drm_plane *plane, struct drm_atomic_commit *state)
{
	vdp_rmw(to_vdp(plane->dev), GFX_CTRL, GFX_CTRL_EN, 0);
}

static const struct drm_plane_helper_funcs vdp_plane_helper_funcs = {
	.atomic_check = vdp_plane_atomic_check,
	.atomic_update = vdp_plane_atomic_update,
	.atomic_disable = vdp_plane_atomic_disable,
};

static const struct drm_plane_funcs vdp_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

static const u32 vdp_formats[] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888 };

/* CRTC */

static enum drm_mode_status vdp_crtc_mode_valid(struct drm_crtc *crtc,
						const struct drm_display_mode *mode)
{
	return drm_mode_match(mode, &to_vdp(crtc->dev)->mode, DRM_MODE_MATCH_TIMINGS) ?
	       MODE_OK : MODE_BAD;
}

static void vdp_crtc_atomic_enable(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	drm_crtc_vblank_on(crtc);
}

static void vdp_crtc_atomic_disable(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	struct vdp *vdp = to_vdp(crtc->dev);

	drm_crtc_vblank_off(crtc);
	vdp_rmw(vdp, GFX_CTRL, GFX_CTRL_EN, 0);
	writel(1, vdp->base + GFX_UPDATE);
	msleep(40);	/* more than a frame: the buffer may be freed after this */

	spin_lock_irq(&crtc->dev->event_lock);
	if (crtc->state->event) {
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		crtc->state->event = NULL;
	}
	spin_unlock_irq(&crtc->dev->event_lock);
}

static void vdp_crtc_atomic_flush(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	struct vdp *vdp = to_vdp(crtc->dev);
	struct drm_pending_vblank_event *event = crtc->state->event;
	unsigned long flags;
	u32 val;

	crtc->state->event = NULL;
	if (event && drm_crtc_vblank_get(crtc)) {
		spin_lock_irqsave(&crtc->dev->event_lock, flags);
		drm_crtc_send_vblank_event(crtc, event);
		spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
		event = NULL;
	}

	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	/*
	 * The vblank interrupt comes a few lines before the frame ends, and it
	 * completes the event. Stay out of that window (at most about 0.1 ms),
	 * or the old buffer would be reported free while still on screen.
	 */
	if (readl_poll_timeout_atomic(vdp->base + DHD_STATE, val,
				      FIELD_GET(DHD_STATE_LINE, val) < vdp->vblank_line - 2,
				      1, 1000))
		drm_warn_once(&vdp->drm, "display channel is not running\n");
	/* an interrupt of the previous frame that nobody has handled yet */
	if (event)
		writel(VDP_INT_LINE2, vdp->base + VDP_INT_STATUS);
	writel(1, vdp->base + GFX_UPDATE);
	if (event)
		drm_crtc_arm_vblank_event(crtc, event);
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
}

static const struct drm_crtc_helper_funcs vdp_crtc_helper_funcs = {
	.mode_valid = vdp_crtc_mode_valid,
	.atomic_check = drm_crtc_helper_atomic_check,
	.atomic_enable = vdp_crtc_atomic_enable,
	.atomic_disable = vdp_crtc_atomic_disable,
	.atomic_flush = vdp_crtc_atomic_flush,
};

static int vdp_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct vdp *vdp = to_vdp(crtc->dev);

	writel(VDP_INT_LINE2, vdp->base + VDP_INT_STATUS);
	writel(VDP_INT_LINE2, vdp->base + VDP_INT_MASK);
	return 0;
}

static void vdp_crtc_disable_vblank(struct drm_crtc *crtc)
{
	writel(0, to_vdp(crtc->dev)->base + VDP_INT_MASK);
}

static const struct drm_crtc_funcs vdp_crtc_funcs = {
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.reset = drm_atomic_helper_crtc_reset,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank = vdp_crtc_enable_vblank,
	.disable_vblank = vdp_crtc_disable_vblank,
};

static irqreturn_t vdp_irq(int irq, void *data)
{
	struct vdp *vdp = data;
	u32 status = readl(vdp->base + VDP_INT_STATUS);

	if (!status)
		return IRQ_NONE;
	writel(status, vdp->base + VDP_INT_STATUS);
	if (status & VDP_INT_LINE2)
		drm_crtc_handle_vblank(vdp->crtc);
	return IRQ_HANDLED;
}

/* connector */

static int vdp_connector_get_modes(struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &to_vdp(connector->dev)->mode);
}

static const struct drm_connector_helper_funcs vdp_connector_helper_funcs = {
	.get_modes = vdp_connector_get_modes,
};

static const struct drm_connector_funcs vdp_connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/* device */

static const struct drm_mode_config_funcs vdp_mode_config_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const struct drm_mode_config_helper_funcs vdp_mode_config_helpers = {
	.atomic_commit_tail = drm_atomic_helper_commit_tail_rpm,
};

DEFINE_DRM_GEM_DMA_FOPS(vdp_fops);

static const struct drm_driver vdp_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &vdp_fops,
	DRM_GEM_DMA_DRIVER_OPS,
	DRM_FBDEV_DMA_DRIVER_OPS,
	.name = "hi3798cv200-vdp",
	.desc = "HiSilicon Hi3798CV200 display",
	.major = 1,
};

/* the mode that is on the wire now */
static int vdp_read_mode(struct vdp *vdp)
{
	struct drm_display_mode *m = &vdp->mode;
	u32 ctrl = readl(vdp->base + DHD_CTRL);
	u32 v = readl(vdp->base + DHD_VSYNC);
	u32 h = readl(vdp->base + DHD_HSYNC1);
	u32 pw = readl(vdp->base + DHD_PWIDTH);

	if (!(ctrl & DHD_CTRL_EN) || !(ctrl & DHD_CTRL_PROGRESSIVE))
		return -ENODEV;

	m->hdisplay = FIELD_GET(DHD_HACT, h) + 1;
	m->hsync_start = m->hdisplay + FIELD_GET(DHD_HFB, readl(vdp->base + DHD_HSYNC2)) + 1;
	m->hsync_end = m->hsync_start + FIELD_GET(DHD_HPW, pw) + 1;
	m->htotal = m->hsync_start + FIELD_GET(DHD_HBB, h) + 1;
	m->vdisplay = FIELD_GET(DHD_VACT, v) + 1;
	m->vsync_start = m->vdisplay + FIELD_GET(DHD_VFB, v) + 1;
	m->vsync_end = m->vsync_start + FIELD_GET(DHD_VPW, pw) + 1;
	m->vtotal = m->vsync_start + FIELD_GET(DHD_VBB, v) + 1;
	if (m->hdisplay != 1920 || m->vdisplay != 1080 || m->htotal != 2200 || m->vtotal != 1125)
		return -ENODEV;
	m->clock = 148352;		/* 59.94 Hz: measured on the TT01 */
	m->flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
	m->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(m);
	/* the line counter starts at the vsync pulse */
	vdp->vblank_line = FIELD_GET(DHD_VBB, v) + 1 + m->vdisplay;
	return 0;
}

static int vdp_modeset_init(struct vdp *vdp)
{
	struct drm_device *drm = &vdp->drm;
	struct drm_encoder *encoder;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.min_width = vdp->mode.hdisplay;
	drm->mode_config.min_height = vdp->mode.vdisplay;
	drm->mode_config.max_width = 4096;
	drm->mode_config.max_height = 4096;
	drm->mode_config.funcs = &vdp_mode_config_funcs;
	drm->mode_config.helper_private = &vdp_mode_config_helpers;

	vdp->plane = __drmm_universal_plane_alloc(drm, sizeof(*vdp->plane), 0, 1, &vdp_plane_funcs,
						  vdp_formats, ARRAY_SIZE(vdp_formats), NULL,
						  DRM_PLANE_TYPE_PRIMARY, NULL);
	if (IS_ERR(vdp->plane))
		return PTR_ERR(vdp->plane);
	drm_plane_helper_add(vdp->plane, &vdp_plane_helper_funcs);
	ret = drm_plane_create_blend_mode_property(vdp->plane, BIT(DRM_MODE_BLEND_PREMULTI));
	if (ret)
		return ret;

	vdp->crtc = __drmm_crtc_alloc_with_planes(drm, sizeof(*vdp->crtc), 0, vdp->plane, NULL,
						  &vdp_crtc_funcs, NULL);
	if (IS_ERR(vdp->crtc))
		return PTR_ERR(vdp->crtc);
	drm_crtc_helper_add(vdp->crtc, &vdp_crtc_helper_funcs);

	encoder = drmm_plain_encoder_alloc(drm, NULL, DRM_MODE_ENCODER_TMDS, NULL);
	if (IS_ERR(encoder))
		return PTR_ERR(encoder);
	encoder->possible_crtcs = drm_crtc_mask(vdp->crtc);

	ret = drmm_connector_init(drm, &vdp->connector, &vdp_connector_funcs,
				  DRM_MODE_CONNECTOR_HDMIA, NULL);
	if (ret)
		return ret;
	drm_connector_helper_add(&vdp->connector, &vdp_connector_helper_funcs);
	ret = drm_connector_attach_encoder(&vdp->connector, encoder);
	if (ret)
		return ret;

	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;
	drm_mode_config_reset(drm);
	return 0;
}

static int vdp_probe(struct platform_device *pdev)
{
	struct vdp *vdp;
	int irq, ret;

	vdp = devm_drm_dev_alloc(&pdev->dev, &vdp_driver, struct vdp, drm);
	if (IS_ERR(vdp))
		return PTR_ERR(vdp);
	platform_set_drvdata(pdev, vdp);

	vdp->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vdp->base))
		return PTR_ERR(vdp->base);
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	ret = vdp_read_mode(vdp);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "no running 1080p mode to take over\n");
	ret = vdp_modeset_init(vdp);
	if (ret)
		return ret;

	/* drop the interrupts of the previous OS */
	writel(0, vdp->base + VDP_INT_MASK);
	writel(~0, vdp->base + VDP_INT_STATUS);
	vdp_rmw(vdp, DHD_LINE_THD, DHD_LINE_THD2, FIELD_PREP(DHD_LINE_THD2, vdp->vblank_line));
	vdp_rmw(vdp, DHD_CTRL, 0, DHD_CTRL_UPDATE);
	ret = devm_request_irq(&pdev->dev, irq, vdp_irq, 0, dev_name(&pdev->dev), vdp);
	if (ret)
		return ret;

	ret = aperture_remove_all_conflicting_devices(vdp_driver.name);
	if (ret)
		return ret;
	ret = drm_dev_register(&vdp->drm, 0);
	if (ret)
		return ret;
	drm_client_setup(&vdp->drm, NULL);
	return 0;
}

static void vdp_remove(struct platform_device *pdev)
{
	struct vdp *vdp = platform_get_drvdata(pdev);

	drm_dev_unregister(&vdp->drm);
	drm_atomic_helper_shutdown(&vdp->drm);
	writel(0, vdp->base + VDP_INT_MASK);
}

static void vdp_shutdown(struct platform_device *pdev)
{
	drm_atomic_helper_shutdown(&((struct vdp *)platform_get_drvdata(pdev))->drm);
}

static const struct of_device_id vdp_of_match[] = {
	{ .compatible = "hisilicon,hi3798cv200-vdp" },
	{ }
};
MODULE_DEVICE_TABLE(of, vdp_of_match);

static struct platform_driver vdp_platform_driver = {
	.probe = vdp_probe,
	.remove = vdp_remove,
	.shutdown = vdp_shutdown,
	.driver = {
		.name = "hi3798cv200-vdp",
		.of_match_table = vdp_of_match,
	},
};
module_platform_driver(vdp_platform_driver);

MODULE_DESCRIPTION("HiSilicon Hi3798CV200 display driver");
MODULE_LICENSE("GPL");
