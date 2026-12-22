/*
 * Start CPU3 in AArch64 on TT01 (stock Android kernel): use the TrustedCore
 * monitor's SMC 0xF7/0xF6 (unchecked ldm/stm at r12, monitor mode) to set
 * the PERI_CTRL AArch64-mode bit and RVBAR, then reset CPU3 through the CRG.
 * CPU3 runs a stub that records CurrentEL and counts. Fails the load on purpose.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/kallsyms.h>
#include <linux/mm.h>

#define PERI_CPU_MODE	0xf8a80030	/* +0x34 RVBAR, from Poplar l-loader */
#define CRG_BASE	0xf8a22000

static const u32 stub[] = {	/* a64stub.S */
	0x10000200, 0xd5384241, 0xb9000401, 0xd53800a1, 0xb9000801, 0x52814c82,
	0xb9000c02, 0x52800001, 0x11000421, 0xb9000001, 0x17fffffe,
};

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

static int __init a64test_init(void)
{
	void (*flush)(void *, size_t);
	u32 orig[7], v[7], now[7];
	void __iomem *crg;
	struct page *pg;
	volatile u32 *data;
	unsigned long flags;
	phys_addr_t pa;
	void *va;
	u32 clk, rst;
	int i;

	flush = (void *)kallsyms_lookup_name("v7_flush_kern_dcache_area");
	crg = ioremap(CRG_BASE, SZ_4K);
	pg = alloc_pages(GFP_KERNEL, 4);	/* 64 KiB, naturally aligned */
	if (!flush || !crg || !pg)
		return -ENOMEM;
	va = page_address(pg);
	pa = page_to_phys(pg);
	memset(va, 0, SZ_64K);
	memcpy(va, stub, sizeof(stub));
	data = va + 0x40;
	flush(va, SZ_64K);

	if (cpu_online(3))
		pr_alert("a64test: cpu_down(3)=%d\n", cpu_down(3));
	msleep(100);

	local_irq_save(flags);
	smc_f7(PERI_CPU_MODE, orig);
	memcpy(v, orig, sizeof(v));
	v[0] |= BIT(3);
	v[1] = pa;
	smc_f6(PERI_CPU_MODE, v);
	smc_f7(PERI_CPU_MODE, now);
	local_irq_restore(flags);
	pr_alert("a64test: stub pa=%pa mode/rvbar %08x %08x -> %08x %08x (rest %08x %08x)\n",
		 &pa, orig[0], orig[1], now[0], now[1], now[2], now[3]);

	/* same release sequence as the stock slave_cores_power_up() */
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

	for (i = 0; i < 5; i++) {
		msleep(50);
		flush(va, 256);
		pr_alert("a64test: t=%d cnt=%08x CurrentEL=%08x mpidr=%08x magic=%08x\n",
			 (i + 1) * 50, data[0], data[1], data[2], data[3]);
	}

	local_irq_save(flags);
	smc_f6(PERI_CPU_MODE, orig);	/* CPU3 keeps running; its pages are leaked on purpose */
	smc_f7(PERI_CPU_MODE, now);
	local_irq_restore(flags);
	pr_alert("a64test: restored mode/rvbar %08x %08x\n", now[0], now[1]);
	iounmap(crg);
	return -EAGAIN;
}
module_init(a64test_init);
MODULE_LICENSE("GPL");
