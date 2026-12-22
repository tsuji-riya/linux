/*
 * Take the display processor (VDP) away from Android before the jump.
 * Android scans out, and writes a downscaled copy back to RAM (WBC, for CVBS),
 * through an SMMU page table in ordinary RAM that the next kernel overwrites;
 * the stock drivers have no shutdown hook. Register map: hdmi.md in
 * tt01-firmware-dump. HDMI TX and timing are left running as they are.
 */
#define VDP_BASE	0xf8cc0000
#define VDP_SIZE	0x10000
#define VDP_EN		0x80000000u	/* control bit 31 of every unit */

#define FB_WIDTH	1920		/* must match the DT simple-framebuffer */
#define FB_HEIGHT	1080
#define FB_STRIDE	(FB_WIDTH * 4)

static const struct { u16 ctrl, stride, upd, n; } vdp_units[] = {
	{ 0x9000, 0x400, 0x004, 3 },	/* WBC: write-back, stop first */
	{ 0x0800, 0x800, 0x700, 6 },	/* video layers */
	{ 0x7000, 0x200, 0x004, 6 },	/* graphics layers, 0 = main screen */
};
#define VDP_GFX0	0x7000

/*
 * Stop all VDP memory traffic; with fb != 0 keep graphics layer 0 and point it
 * at that physical address, linear XRGB8888, bypassing the SMMU. The new
 * settings are latched at vsync: wait more than a frame before going on.
 */
static void vdp_take_over(void __iomem *vdp, u32 fb)
{
	int i, j;

	for (i = 0; i < ARRAY_SIZE(vdp_units); i++) {
		for (j = 0; j < vdp_units[i].n; j++) {
			u32 ctrl = vdp_units[i].ctrl + j * vdp_units[i].stride;
			u32 v = readl(vdp + ctrl);

			if (!(v & VDP_EN) || (fb && ctrl == VDP_GFX0))
				continue;
			writel(v & ~VDP_EN, vdp + ctrl);
			writel(1, vdp + ctrl + vdp_units[i].upd);
		}
	}
	if (!fb)
		return;
	writel(fb, vdp + VDP_GFX0 + 0x10);
	writel((readl(vdp + VDP_GFX0 + 0x1c) & ~0xffffu) | FB_STRIDE / 16, vdp + VDP_GFX0 + 0x1c);
	writel(readl(vdp + VDP_GFX0 + 0x28) | 3, vdp + VDP_GFX0 + 0x28);	/* SMMU bypass */
	/* bit 25: decompression, bits 7:0: pixel format (0x60 = XRGB8888) */
	writel((readl(vdp + VDP_GFX0) & ~0x020000ffu) | VDP_EN | 0x60, vdp + VDP_GFX0);
	writel(1, vdp + VDP_GFX0 + 0x04);
}
