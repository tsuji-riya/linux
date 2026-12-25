// SPDX-License-Identifier: GPL-2.0-only
/*
 * HiSilicon Hi3798CV200 display processor (VDP): graphics layer 0 on display
 * channel 0, and the HDMI transmitter behind it.
 *
 * The register layout comes from observing the hardware and the stock firmware;
 * there is no public documentation.
 *
 * The previous OS has to leave the clocks on: only the mode is set up here.
 */
#include <linux/aperture.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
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
#define GFX_SIZE		0x7020
#define GFX_SMMU		0x7028
#define  GFX_SMMU_BYPASS	GENMASK(1, 0)

#define GFX_DISP_START		0x7080
#define GFX_DISP_END		0x7084
#define GFX_VIDEO_START		0x7088
#define GFX_VIDEO_END		0x708c
#define  GFX_Y			GENMASK(23, 12)
#define  GFX_X			GENMASK(11, 0)

/* graphics processor 0, between the layer and the mixer; same size format as the layer */
#define GP_UPDATE		0x8004
#define GP_OUT_SIZE		0x8008
#define GP_IN_SIZE		0x800c
#define GP_DISP_END		0x8104
#define GP_VIDEO_END		0x810c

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
#define DHD_SYNC_INV		0xc020	/* what the HDMI transmitter gets */
#define  DHD_VSYNC_INV		BIT(10)
#define  DHD_HSYNC_INV		BIT(9)
#define DHD_STATE		0xc0f0
#define  DHD_STATE_LINE		GENMASK(15, 3)	/* 0 = first line of the vsync pulse */

/* CRG: pixel clock = 24 MHz / REFDIV * (FBDIV + FRAC / 2^24) / POSTDIV1 / POSTDIV2 / 4 */
#define CRG_VPLL0		0x28
#define  VPLL_POSTDIV2		GENMASK(30, 28)
#define  VPLL_POSTDIV1		GENMASK(26, 24)
#define  VPLL_FRAC		GENMASK(23, 0)
#define  VPLL0_MASK		GENMASK(30, 0)
#define CRG_VPLL1		0x2c
#define  VPLL_REFDIV		GENMASK(17, 12)
#define  VPLL_FBDIV		GENMASK(11, 0)
#define  VPLL1_MASK		GENMASK(27, 0)
#define VPLL_VCO_MIN		800000	/* kHz, the lowest the stock kernel uses */

/* The transmitter's 8-bit registers, numbered as in the stock kernel, 4 bytes apart */
#define HDMI_REG(r)		(((r) - 0x3000) * 4)
#define DDC_SLAVE		0x30ed
#define DDC_SEGMENT		0x30ee
#define DDC_OFFSET		0x30ef
#define DDC_COUNT_L		0x30f0
#define DDC_COUNT_H		0x30f1
#define DDC_STATUS		0x30f2
#define  DDC_STATUS_NO_ACK	BIT(5)
#define  DDC_STATUS_BUSY	BIT(4)
#define DDC_CMD			0x30f3
#define  DDC_CMD_READ_SEGMENT	0x2
#define  DDC_CMD_CLEAR_FIFO	0x9
#define  DDC_CMD_ABORT		0xf
#define DDC_FIFO		0x30f4
#define DDC_FIFO_COUNT		0x30f5
#define  DDC_FIFO_COUNT_MASK	GENMASK(4, 0)
#define PHY_CLK_RANGE		0x3222
#define  PHY_CLK_RANGE_MASK	GENMASK(1, 0)
#define HDMI_PLUG		0x363b
#define  HDMI_PLUG_HPD		0x05
#define INFOFRAME_SEL		0x36bf
#define  INFOFRAME_SEL_AVI	0
#define INFOFRAME_DATA		0x36c0
#define INFOFRAME_CTRL		0x36df
#define  INFOFRAME_SEND		GENMASK(7, 6)
#define PHY_CTRL1		0x37b2
#define  PHY_CTRL1_ON		0xa7
#define PHY_CTRL2		0x37f8
#define  PHY_CTRL2_ON		BIT(4)
#define HDCP2_CTRL		0x3800
#define  HDCP2_CTRL_RUN		0x05
#define HDCP2_RESET		0x38b5
#define HDCP2_HOLD		0x38b6
#define HDCP2_AUTH		0x38bd
#define  HDCP2_AUTH_POLL	0x81

struct vdp {
	struct drm_device drm;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	struct drm_connector connector;
	struct drm_display_mode mode;	/* what the hardware is set to */
	void __iomem *base;
	void __iomem *hdmi;
	struct regmap *crg;
	u32 vblank_line;
};

#define to_vdp(d) container_of(d, struct vdp, drm)

static void vdp_rmw(struct vdp *vdp, u32 reg, u32 mask, u32 val)
{
	writel((readl(vdp->base + reg) & ~mask) | val, vdp->base + reg);
}

static u8 hdmi_read(struct vdp *vdp, u32 reg)
{
	return readl(vdp->hdmi + HDMI_REG(reg));
}

static void hdmi_write(struct vdp *vdp, u32 reg, u8 val)
{
	writel(val, vdp->hdmi + HDMI_REG(reg));
}

static void hdmi_rmw(struct vdp *vdp, u32 reg, u8 mask, u8 val)
{
	hdmi_write(vdp, reg, (hdmi_read(vdp, reg) & ~mask) | val);
}

/*
 * The stock kernel leaves the HDCP 2 engine polling the display every 56 ms,
 * and as long as it does, the DDC master ignores our commands.
 */
static void vdp_stop_hdcp(struct vdp *vdp)
{
	hdmi_rmw(vdp, HDCP2_HOLD, 0, BIT(0));
	hdmi_rmw(vdp, HDCP2_AUTH, HDCP2_AUTH_POLL, 0);
	hdmi_rmw(vdp, HDCP2_RESET, 0, BIT(0));
	hdmi_rmw(vdp, HDCP2_RESET, BIT(0), 0);
	hdmi_rmw(vdp, HDCP2_CTRL, HDCP2_CTRL_RUN, 0);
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
	u32 last;

	if (!new->visible) {
		vdp_rmw(vdp, GFX_CTRL, GFX_CTRL_EN, 0);
		return;
	}
	writel(drm_fb_dma_get_gem_addr(new->fb, new, 0), vdp->base + GFX_ADDR);
	vdp_rmw(vdp, GFX_STRIDE, GFX_STRIDE_16B, new->fb->pitches[0] / 16);
	vdp_rmw(vdp, GFX_SMMU, 0, GFX_SMMU_BYPASS);
	last = FIELD_PREP(GFX_Y, drm_rect_height(&new->dst) - 1) |
	       FIELD_PREP(GFX_X, drm_rect_width(&new->dst) - 1);
	writel(last, vdp->base + GFX_SIZE);
	writel(0, vdp->base + GFX_DISP_START);
	writel(last, vdp->base + GFX_DISP_END);
	writel(0, vdp->base + GFX_VIDEO_START);
	writel(last, vdp->base + GFX_VIDEO_END);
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
	if (mode->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN | DRM_MODE_FLAG_DBLCLK))
		return MODE_BAD;
	/* shortcut: 1080p60 and below, 4K needs the faster PHY settings and has not been tried */
	if (mode->clock < 25000)
		return MODE_CLOCK_LOW;
	if (mode->clock > 165000)
		return MODE_CLOCK_HIGH;
	if (mode->hdisplay > 1920)
		return MODE_BAD_HVALUE;
	if (mode->vdisplay > 1200 || mode->vsync_end - mode->vsync_start > 256)
		return MODE_BAD_VVALUE;
	return MODE_OK;
}

static void vdp_set_pixel_clock(struct vdp *vdp, u32 khz)
{
	u32 div = DIV_ROUND_UP(VPLL_VCO_MIN, khz * 4), div2 = 1;
	u64 fb;

	/* the reference is 12 MHz after REFDIV = 2 */
	if (div > 7) {
		div2 = 2;
		div = DIV_ROUND_UP(div, 2);
	}
	fb = div_u64((u64)khz * 4 * div * div2 << 24, 12000);
	regmap_update_bits(vdp->crg, CRG_VPLL0, VPLL0_MASK,
			   FIELD_PREP(VPLL_POSTDIV2, div2) | FIELD_PREP(VPLL_POSTDIV1, div) |
			   FIELD_PREP(VPLL_FRAC, fb & VPLL_FRAC));
	regmap_update_bits(vdp->crg, CRG_VPLL1, VPLL1_MASK,
			   FIELD_PREP(VPLL_REFDIV, 2) | FIELD_PREP(VPLL_FBDIV, fb >> 24));
}

/*
 * Only adapt the infoframe of the previous OS: it says which colours the
 * transmitter sends.
 * shortcut: the audio driver uses INFOFRAME_SEL too, a mode set while it
 * prepares a stream can mix them up. Needs a shared lock if that ever shows.
 */
static void vdp_set_avi_infoframe(struct vdp *vdp, const struct drm_display_mode *mode)
{
	struct hdmi_avi_infoframe avi;
	u8 frame[31], sum = 0;
	int i;

	if (drm_hdmi_avi_infoframe_from_display_mode(&avi, &vdp->connector, mode))
		return;
	hdmi_rmw(vdp, INFOFRAME_SEL, 0xf, INFOFRAME_SEL_AVI);
	for (i = 0; i < ARRAY_SIZE(frame); i++)
		frame[i] = hdmi_read(vdp, INFOFRAME_DATA + i);
	if (frame[0] != 0x80 + HDMI_INFOFRAME_TYPE_AVI && frame[0] != HDMI_INFOFRAME_TYPE_AVI) {
		drm_warn(&vdp->drm, "no AVI infoframe to adapt (type 0x%x)\n", frame[0]);
		return;
	}
	/* picture aspect ratio, active format same as picture, video code */
	frame[5] = (frame[5] & 0xc0) | avi.picture_aspect << 4 | 8;
	frame[7] = avi.video_code;
	frame[3] = 0;
	for (i = 0; i < ARRAY_SIZE(frame); i++)
		sum += frame[i];
	frame[3] = -sum;
	for (i = 0; i < ARRAY_SIZE(frame); i++)
		hdmi_write(vdp, INFOFRAME_DATA + i, frame[i]);
	hdmi_rmw(vdp, INFOFRAME_CTRL, 0, INFOFRAME_SEND);
}

static void vdp_set_mode(struct vdp *vdp, const struct drm_display_mode *mode)
{
	u32 vbb = mode->vtotal - mode->vsync_start;
	u32 last = FIELD_PREP(GFX_Y, mode->vdisplay - 1) | FIELD_PREP(GFX_X, mode->hdisplay - 1);

	vdp_rmw(vdp, DHD_CTRL, DHD_CTRL_EN, DHD_CTRL_UPDATE);
	msleep(40);	/* off at the end of the frame */
	vdp_set_pixel_clock(vdp, mode->clock);
	writel(FIELD_PREP(DHD_VACT, mode->vdisplay - 1) | FIELD_PREP(DHD_VBB, vbb - 1) |
	       FIELD_PREP(DHD_VFB, mode->vsync_start - mode->vdisplay - 1),
	       vdp->base + DHD_VSYNC);
	writel(FIELD_PREP(DHD_HACT, mode->hdisplay - 1) |
	       FIELD_PREP(DHD_HBB, mode->htotal - mode->hsync_start - 1), vdp->base + DHD_HSYNC1);
	writel(FIELD_PREP(DHD_HFB, mode->hsync_start - mode->hdisplay - 1),
	       vdp->base + DHD_HSYNC2);
	vdp_rmw(vdp, DHD_PWIDTH, DHD_HPW | DHD_VPW,
		FIELD_PREP(DHD_HPW, mode->hsync_end - mode->hsync_start - 1) |
		FIELD_PREP(DHD_VPW, mode->vsync_end - mode->vsync_start - 1));
	vdp_rmw(vdp, DHD_SYNC_INV, DHD_VSYNC_INV | DHD_HSYNC_INV,
		(mode->flags & DRM_MODE_FLAG_NVSYNC ? DHD_VSYNC_INV : 0) |
		(mode->flags & DRM_MODE_FLAG_NHSYNC ? DHD_HSYNC_INV : 0));
	writel(last, vdp->base + GP_IN_SIZE);
	writel(last, vdp->base + GP_OUT_SIZE);
	writel(last, vdp->base + GP_DISP_END);
	writel(last, vdp->base + GP_VIDEO_END);
	writel(1, vdp->base + GP_UPDATE);
	/* the line counter starts at the vsync pulse */
	vdp->vblank_line = vbb + mode->vdisplay;
	vdp_rmw(vdp, DHD_LINE_THD, DHD_LINE_THD2, FIELD_PREP(DHD_LINE_THD2, vdp->vblank_line));
	hdmi_rmw(vdp, PHY_CLK_RANGE, PHY_CLK_RANGE_MASK, mode->clock < 74250 ? 3 : 2);
	vdp_set_avi_infoframe(vdp, mode);
	vdp_rmw(vdp, DHD_CTRL, 0, DHD_CTRL_EN | DHD_CTRL_PROGRESSIVE | DHD_CTRL_UPDATE);
	drm_mode_copy(&vdp->mode, mode);
}

static void vdp_crtc_atomic_enable(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	struct vdp *vdp = to_vdp(crtc->dev);
	const struct drm_display_mode *mode = &crtc->state->adjusted_mode;

	if (!drm_mode_match(mode, &vdp->mode, DRM_MODE_MATCH_TIMINGS | DRM_MODE_MATCH_CLOCK))
		vdp_set_mode(vdp, mode);
	hdmi_rmw(vdp, PHY_CTRL2, 0, PHY_CTRL2_ON);
	usleep_range(1000, 2000);
	hdmi_rmw(vdp, PHY_CTRL1, 0, PHY_CTRL1_ON);
	drm_crtc_vblank_on(crtc);
}

static void vdp_crtc_atomic_disable(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	struct vdp *vdp = to_vdp(crtc->dev);

	drm_crtc_vblank_off(crtc);
	vdp_rmw(vdp, GFX_CTRL, GFX_CTRL_EN, 0);
	writel(1, vdp->base + GFX_UPDATE);
	msleep(50);	/* more than a frame: the buffer may be freed after this */
	hdmi_rmw(vdp, PHY_CTRL2, PHY_CTRL2_ON, 0);
	hdmi_rmw(vdp, PHY_CTRL1, PHY_CTRL1_ON, 0);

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

static int vdp_edid_read_block(void *data, u8 *buf, unsigned int block, size_t len)
{
	struct vdp *vdp = data;
	unsigned long timeout = jiffies + msecs_to_jiffies(200);
	int i = 0, ret = 0;
	u32 val;

	if (readl_poll_timeout(vdp->hdmi + HDMI_REG(DDC_STATUS), val, !(val & DDC_STATUS_BUSY),
			       1000, 50000))
		return -EBUSY;
	hdmi_write(vdp, DDC_CMD, DDC_CMD_ABORT);
	hdmi_write(vdp, DDC_SLAVE, DDC_ADDR << 1);
	hdmi_write(vdp, DDC_SEGMENT, block / 2);
	hdmi_write(vdp, DDC_OFFSET, block % 2 * EDID_LENGTH);
	hdmi_write(vdp, DDC_COUNT_H, len >> 8);
	hdmi_write(vdp, DDC_COUNT_L, len);
	hdmi_write(vdp, DDC_CMD, DDC_CMD_CLEAR_FIFO);
	hdmi_write(vdp, DDC_CMD, DDC_CMD_READ_SEGMENT);
	while (i < len) {
		val = hdmi_read(vdp, DDC_FIFO_COUNT) & DDC_FIFO_COUNT_MASK;
		while (val-- && i < len)
			buf[i++] = hdmi_read(vdp, DDC_FIFO);
		if (i < len && (hdmi_read(vdp, DDC_STATUS) & DDC_STATUS_NO_ACK ||
				time_after(jiffies, timeout))) {
			ret = -EIO;
			break;
		}
		usleep_range(500, 1000);
	}
	hdmi_write(vdp, DDC_CMD, DDC_CMD_ABORT);
	return ret;
}

static int vdp_connector_get_modes(struct drm_connector *connector)
{
	const struct drm_edid *edid;
	int count;

	edid = drm_edid_read_custom(connector, vdp_edid_read_block, to_vdp(connector->dev));
	drm_edid_connector_update(connector, edid);
	count = drm_edid_connector_add_modes(connector);
	drm_edid_free(edid);
	if (!count) {
		count = drm_add_modes_noedid(connector, 1920, 1080);
		drm_set_preferred_mode(connector, 1920, 1080);
	}
	return count;
}

static enum drm_connector_status vdp_connector_detect(struct drm_connector *connector, bool force)
{
	return hdmi_read(to_vdp(connector->dev), HDMI_PLUG) & HDMI_PLUG_HPD ?
	       connector_status_connected : connector_status_disconnected;
}

static const struct drm_connector_helper_funcs vdp_connector_helper_funcs = {
	.get_modes = vdp_connector_get_modes,
};

static const struct drm_connector_funcs vdp_connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.detect = vdp_connector_detect,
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

static int vdp_modeset_init(struct vdp *vdp)
{
	struct drm_device *drm = &vdp->drm;
	struct drm_encoder *encoder;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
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
	/* shortcut: swapping displays between two polls goes unnoticed, needs the HPD interrupt */
	vdp->connector.polled = DRM_CONNECTOR_POLL_CONNECT | DRM_CONNECTOR_POLL_DISCONNECT;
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
	struct resource *res;
	struct vdp *vdp;
	int irq, ret;

	vdp = devm_drm_dev_alloc(&pdev->dev, &vdp_driver, struct vdp, drm);
	if (IS_ERR(vdp))
		return PTR_ERR(vdp);
	platform_set_drvdata(pdev, vdp);

	vdp->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vdp->base))
		return PTR_ERR(vdp->base);
	/* not requested: the HDMI audio driver has it */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!res)
		return -EINVAL;
	vdp->hdmi = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	if (!vdp->hdmi)
		return -ENOMEM;
	vdp->crg = syscon_regmap_lookup_by_phandle(pdev->dev.of_node, "hisilicon,crg");
	if (IS_ERR(vdp->crg))
		return PTR_ERR(vdp->crg);
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	if (!(readl(vdp->base + DHD_CTRL) & DHD_CTRL_EN))
		return dev_err_probe(&pdev->dev, -ENODEV, "the previous OS left the display off\n");
	ret = vdp_modeset_init(vdp);
	if (ret)
		return ret;

	/* drop the interrupts of the previous OS */
	writel(0, vdp->base + VDP_INT_MASK);
	writel(~0, vdp->base + VDP_INT_STATUS);
	ret = devm_request_irq(&pdev->dev, irq, vdp_irq, 0, dev_name(&pdev->dev), vdp);
	if (ret)
		return ret;

	vdp_stop_hdcp(vdp);
	ret = aperture_remove_all_conflicting_devices(vdp_driver.name);
	if (ret)
		return ret;
	ret = drm_dev_register(&vdp->drm, 0);
	if (ret)
		return ret;
	drm_kms_helper_poll_init(&vdp->drm);
	drm_client_setup(&vdp->drm, NULL);
	return 0;
}

static void vdp_remove(struct platform_device *pdev)
{
	struct vdp *vdp = platform_get_drvdata(pdev);

	drm_kms_helper_poll_fini(&vdp->drm);
	drm_dev_unregister(&vdp->drm);
	drm_atomic_helper_shutdown(&vdp->drm);
	writel(0, vdp->base + VDP_INT_MASK);
}

static void vdp_shutdown(struct platform_device *pdev)
{
	struct vdp *vdp = platform_get_drvdata(pdev);

	drm_kms_helper_poll_fini(&vdp->drm);
	drm_atomic_helper_shutdown(&vdp->drm);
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
