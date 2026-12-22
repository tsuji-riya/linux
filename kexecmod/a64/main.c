/*
 * kexec64_tt01: boot an AArch64 kernel on the TT01 from the stock (AArch32)
 * Android kernel.
 *
 * The cores' reset state is chosen by PERI_CTRL (0xf8a80030: AArch64 bit per
 * core, +4: RVBAR), which is secure-only; the stock TrustedCore monitor's SMC
 * 0xF7/0xF6 (unchecked ldm/stm at r12 in monitor mode) is used to set it.
 * Image and DTB are read from files and staged in 4 MiB blocks; CPU3 is reset
 * into the boot wrapper (bootwrap.S) at EL3, which parks/assembles everything
 * and enters the kernel at EL2. CPU0 parks itself here until the wrapper restarts it.
 *
 * The display is taken away from Android first (vdp.h). fb= is the physical
 * address of HIFB_Fb0 (see /proc/media-mem), which the DT hands to simpledrm;
 * fb=0 just turns the screen off.
 *
 * do_jump=0 (default) only stages and reports. Nothing is written to flash.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/kallsyms.h>
#include <linux/mm.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "vdp.h"

#define PERI_CPU_MODE	0xf8a80030
#define CRG_BASE	0xf8a22000
#define WDT_BASE	0xf8a2c000
#define GMAC1_BASE	0xf9841000
#define LED_DATA	0xf8b2c3fc
#define FINAL_BASE	0x00100000UL	/* must match the DT /memreserve/ and release words */
#define DTB_DST		0x00180000UL
#define KERN_DST	0x02000000UL
#define BLOCK_ORDER	10		/* 4 MiB, the stock MAX_ORDER - 1 */
#define STAGE_SIZE	(PAGE_SIZE << BLOCK_ORDER)
#define MAX_BLOCKS	64

static char *image = "/data/local/tmp/Image";
static char *dtb = "/data/local/tmp/hi3798cv200-tt01-a64.dtb";
static bool do_jump;
static uint fb = 0x7ca63000;
module_param(image, charp, 0);
module_param(dtb, charp, 0);
module_param(do_jump, bool, 0);
module_param(fb, uint, 0);

extern const u8 bootwrap_start[], bootwrap_end[];

struct bw_params {
	u32 flag, led_stock;
	u64 kernel_entry, dtb, final_base, nentries;
	struct { u64 src, dst, len; } e[32];
};

static struct page *blocks[MAX_BLOCKS], *rejects[MAX_BLOCKS];
static int nblocks, nrejects;

static noinline void smc_f7(unsigned long addr, u32 o[7])
{
	register u32 r0 asm("r0") = 0xf7;
	register u32 r1 asm("r1"), r2 asm("r2"), r3 asm("r3");
	register u32 r4 asm("r4"), r5 asm("r5"), r6 asm("r6");
	register u32 r12 asm("r12") = addr;

	asm volatile(".arch_extension sec\n\tsmc #0"
		     : "+r"(r0), "=r"(r1), "=r"(r2), "=r"(r3), "=r"(r4), "=r"(r5), "=r"(r6), "+r"(r12)
		     : : "memory");
	o[0] = r0; o[1] = r1; o[2] = r2; o[3] = r3; o[4] = r4; o[5] = r5; o[6] = r6;
}

static noinline void smc_f6(unsigned long addr, const u32 v[7])
{
	register u32 r0 asm("r0") = 0xf6;
	register u32 r1 asm("r1") = v[0], r2 asm("r2") = v[1], r3 asm("r3") = v[2];
	register u32 r4 asm("r4") = v[3], r5 asm("r5") = v[4], r6 asm("r6") = v[5];
	register u32 r7 asm("r7") = v[6];
	register u32 r12 asm("r12") = addr;

	asm volatile(".arch_extension sec\n\tsmc #0"
		     : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7), "+r"(r12)
		     : : "memory");
}

static bool overlaps(phys_addr_t a, size_t n, phys_addr_t b, size_t m)
{
	return a < b + m && b < a + n;
}

/* a 4 MiB block clear of every destination range */
static void *get_block(phys_addr_t *pa, u64 kern_span)
{
	while (nblocks < MAX_BLOCKS && nrejects < MAX_BLOCKS) {
		struct page *pg = alloc_pages(GFP_KERNEL | __GFP_NOWARN, BLOCK_ORDER);

		if (!pg)
			return NULL;
		*pa = page_to_phys(pg);
		if (overlaps(*pa, STAGE_SIZE, FINAL_BASE, SZ_1M) ||
		    overlaps(*pa, STAGE_SIZE, KERN_DST, kern_span)) {
			rejects[nrejects++] = pg;
			continue;
		}
		blocks[nblocks++] = pg;
		return page_address(pg);
	}
	return NULL;
}

static void free_all(void)
{
	while (nblocks)
		__free_pages(blocks[--nblocks], BLOCK_ORDER);
	while (nrejects)
		__free_pages(rejects[--nrejects], BLOCK_ORDER);
}

static void vdp_report(void __iomem *vdp)
{
	int i, j;

	for (i = 0; i < ARRAY_SIZE(vdp_units); i++)
		for (j = 0; j < vdp_units[i].n; j++) {
			u32 c = vdp_units[i].ctrl + j * vdp_units[i].stride;

			if (readl(vdp + c) & VDP_EN)
				pr_alert("kexec64_tt01: VDP unit %#x on: ctrl %08x +10 %08x +1c %08x +28 %08x\n",
					 c, readl(vdp + c), readl(vdp + c + 0x10),
					 readl(vdp + c + 0x1c), readl(vdp + c + 0x28));
		}
	pr_alert("kexec64_tt01: VDP SMMU %08x ttbr %08x, HD channel %08x\n",
		 readl(vdp + 0xf000), readl(vdp + 0xf20c), readl(vdp + 0xc000));
}

/* fb is highmem, so ioremap() refuses it */
static void *map_fb(size_t size)
{
	int i, n = PAGE_ALIGN(size) >> PAGE_SHIFT;
	struct page **pg = vmalloc(n * sizeof(*pg));
	void *va = NULL;

	if (pg) {
		for (i = 0; i < n; i++)
			pg[i] = pfn_to_page((fb >> PAGE_SHIFT) + i);
		va = vmap(pg, n, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
		vfree(pg);
	}
	return va;
}

/*
 * The stock higmac driver has no shutdown hook: left alone, the MAC keeps
 * writing received frames and descriptors into RAM the next kernel reuses.
 */
static void stop_gmac(void __iomem *crg, void __iomem *gmac)
{
	writel(0, gmac + 0x44);		/* PORT_EN */
	writel(0, gmac + 0x5cc);	/* DESC_WR_RD_ENA */
	mdelay(2);			/* let a frame in flight finish */
	/* hold core and interface of both MACs in reset; the next driver releases them */
	writel(readl(crg + 0xcc) | 0xf00, crg + 0xcc);
}

static void park_cpu0(struct bw_params *p, void (*flush)(void *, size_t),
		      void __iomem *vdp, void *fb_va, void __iomem *crg,
		      void __iomem *gmac)
{
	void (*flush_all)(void) = (void *)kallsyms_lookup_name("v7_flush_kern_cache_all");
	void (*die)(unsigned int) = (void *)kallsyms_lookup_name("hi3798cv2x_cpu_die");

	local_irq_disable();
	local_fiq_disable();
	stop_gmac(crg, gmac);
	/* only now: hwcomposer and the VDP irq rewrite the layers every frame */
	if (fb_va) {
		memset(fb_va, 0, FB_STRIDE * FB_HEIGHT);
		wmb();
	}
	vdp_take_over(vdp, fb);
	mdelay(40);		/* > 1 frame, even at 30 Hz */
	if (flush_all)
		flush_all();
	p->flag = 1;
	flush(&p->flag, sizeof(p->flag));
	if (die)
		die(0);		/* stock hotplug park: D-cache off, SMPEN off, wfi */
	for (;;)
		asm volatile("dsb\n\twfi");
}

static int __init kexec64_init(void)
{
	void (*flush)(void *, size_t);
	void (*shutdown)(void);
	void *img = NULL, *fdt = NULL, *bw;
	loff_t img_size, fdt_size;
	struct bw_params *p;
	phys_addr_t bw_pa, pa;
	void __iomem *crg, *gmac, *led, *vdp, *wdt;
	void *fb_va = NULL;
	struct pci_dev *pdev = NULL;
	u32 orig[7], v[7], now[7], clk, rst;
	u64 kern_span, off;
	int ret, n = 0;

	flush = (void *)kallsyms_lookup_name("v7_flush_kern_dcache_area");
	if (!flush)
		return -ENOENT;
	ret = kernel_read_file_from_path(image, &img, &img_size, SZ_256M, READING_UNKNOWN);
	if (ret)
		goto out;
	ret = kernel_read_file_from_path(dtb, &fdt, &fdt_size, SZ_512K, READING_UNKNOWN);
	if (ret)
		goto out;
	ret = -EINVAL;
	if (img_size < 64 || memcmp(img + 56, "ARM\x64", 4) || fdt_size > SZ_512K - SZ_4K)
		goto out;
	/* arm64 Image header: text_offset @8, image_size (incl. bss) @16 */
	kern_span = max_t(u64, *(u64 *)(img + 16), img_size) + *(u64 *)(img + 8);
	ret = -ENOMEM;

	bw = get_block(&bw_pa, kern_span);
	if (!bw)
		goto out;
	memcpy(bw, bootwrap_start, bootwrap_end - bootwrap_start);
	memcpy(bw + SZ_64K, fdt, fdt_size);
	p = bw + 0x800;
	p->kernel_entry = KERN_DST + *(u64 *)(img + 8);
	p->dtb = DTB_DST;
	p->final_base = FINAL_BASE;
	p->e[n].src = bw_pa;		p->e[n].dst = FINAL_BASE;	p->e[n++].len = SZ_4K;
	p->e[n].src = bw_pa + SZ_64K;	p->e[n].dst = DTB_DST;	p->e[n++].len = ALIGN(fdt_size, 8);
	for (off = 0; off < img_size; off += STAGE_SIZE) {
		void *b = get_block(&pa, kern_span);

		if (!b || n == ARRAY_SIZE(p->e))
			goto out;
		memcpy(b, img + off, min_t(u64, STAGE_SIZE, img_size - off));
		p->e[n].src = pa;
		p->e[n].dst = p->kernel_entry + off;
		p->e[n++].len = ALIGN(min_t(u64, STAGE_SIZE, img_size - off), 8);
		flush(b, STAGE_SIZE);
	}
	p->nentries = n;
	flush(bw, STAGE_SIZE);

	pr_alert("kexec64_tt01: Image %lld B (span %llu) -> %#llx, dtb %lld B -> %#lx, wrapper staged at %pa, %d copies, %d blocks rejected\n",
		 img_size, kern_span, p->kernel_entry, fdt_size, DTB_DST, &bw_pa, n, nrejects);
	vdp = ioremap(VDP_BASE, VDP_SIZE);
	if (!vdp)
		goto out;
	vdp_report(vdp);
	if (!do_jump) {
		iounmap(vdp);
		pr_alert("kexec64_tt01: dry run, nothing done\n");
		ret = -EAGAIN;
		goto out;
	}

	crg = ioremap(CRG_BASE, SZ_4K);
	gmac = ioremap(GMAC1_BASE, SZ_4K);
	led = ioremap(LED_DATA & PAGE_MASK, SZ_4K);
	if (fb)
		fb_va = map_fb(FB_STRIDE * FB_HEIGHT);
	if (!crg || !gmac || !led || (fb && !fb_va))
		goto out;
	p->led_stock = readl(led + (LED_DATA & ~PAGE_MASK));
	flush(p, sizeof(*p));
	/* SP805: reset the SoC in ~60 s if this hangs; the wrapper restarts it */
	wdt = ioremap(WDT_BASE, SZ_4K);
	if (!wdt)
		goto out;
	writel(0x1acce551, wdt + 0xc00);
	writel(30 * 24000000, wdt);
	writel(3, wdt + 8);

	/* while the drivers still work: cpu_down() can hang after device_shutdown() */
	cpu_down(1);
	cpu_down(2);
	cpu_down(3);
	/*
	 * The Wi-Fi driver's shutdown hook leaves the card a bus master, and the
	 * PCI core only clears that bit for a real kexec. Has to come first:
	 * device_shutdown() stops the PCIe clocks, and a config access after
	 * that resets the SoC.
	 */
	for_each_pci_dev(pdev) {
		/* the Wi-Fi driver's threads would touch the card after that too */
		if (pdev->hdr_type == PCI_HEADER_TYPE_NORMAL)
			device_release_driver(&pdev->dev);
		pci_clear_master(pdev);
	}
	/*
	 * Quiesce devices the way a real kexec/reboot does: Android leaves gmac rx,
	 * USB schedules etc. running, and their DMA would land in RAM the arm64
	 * kernel reuses (it allocates top-down across all of RAM).
	 */
	shutdown = (void *)kallsyms_lookup_name("device_shutdown");
	if (shutdown) {
		pr_alert("kexec64_tt01: device_shutdown()\n");
		shutdown();
	}
	/* in case Android brought one back */
	cpu_down(1);
	cpu_down(2);
	cpu_down(3);
	msleep(50);

	smc_f7(PERI_CPU_MODE, orig);
	memcpy(v, orig, sizeof(v));
	v[0] |= BIT(3);
	v[1] = bw_pa;
	smc_f6(PERI_CPU_MODE, v);
	smc_f7(PERI_CPU_MODE, now);
	pr_alert("kexec64_tt01: PERI mode/rvbar %08x %08x -> %08x %08x; starting CPU3\n",
		 orig[0], orig[1], now[0], now[1]);
	msleep(20);

	/* release CPU3 as the stock slave_cores_power_up() does */
	rst = readl_relaxed(crg + 0x50);
	writel(rst | BIT(11) | BIT(15), crg + 0x50);
	udelay(10);
	clk = readl_relaxed(crg + 0x48);
	writel(0x206, crg + 0x48);
	writel(0x606, crg + 0x48);
	writel(readl_relaxed(crg + 0x50) & ~BIT(15), crg + 0x50);
	writel(readl_relaxed(crg + 0x50) & ~BIT(11), crg + 0x50);
	writel(clk & ~0x400, crg + 0x48);
	writel(clk, crg + 0x48);

	park_cpu0(p, flush, vdp, fb_va, crg, gmac);	/* does not return */
out:
	free_all();
	vfree(img);
	vfree(fdt);
	return ret;
}
module_init(kexec64_init);
MODULE_LICENSE("GPL");
