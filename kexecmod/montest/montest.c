/* montest: can SMC 0xF6 write the TrustedCore monitor's own code (RAM only)? step=0 reads, step=1 writes */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/smp.h>

static int step;
module_param(step, int, 0);
static uint rd[8];
static int nrd;
module_param_array(rd, uint, &nrd, 0);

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


static u32 out[7], res;
static void on_cpu0(void *x)
{
	u32 v[7], w[7]; int i;

	smc_f7(0xc0038860, out);
	pr_alert("montest: c0038860 %08x %08x %08x %08x\n", out[0], out[1], out[2], out[3]);
	smc_f7(0xc0038920, w);
	pr_alert("montest: c0038920 %08x %08x %08x %08x %08x %08x %08x\n", w[0], w[1], w[2], w[3], w[4], w[5], w[6]);
	for (i = 0; i < nrd; i++) {
		smc_f7(rd[i], w);
		pr_alert("montest: %08x: %08x %08x %08x %08x %08x %08x %08x\n", rd[i], w[0], w[1], w[2], w[3], w[4], w[5], w[6]);
	}
	if (!step)
		return;
	memcpy(v, w, sizeof(v));
	v[0] = 0xe3a01055;	/* mov r1, #0x55: the loop for unknown calls now returns */
	v[1] = 0xe1b0f00e;	/* movs pc, lr */
	smc_f6(0xc0038920, v);
	smc_f7(0xc0038920, w);
	pr_alert("montest: written, now %08x %08x\n", w[0], w[1]);
	if (step < 2)
		return;
	{
		static u8 evict[SZ_256K]; volatile u8 *e = evict; register u32 r0 asm("r0"), r1 asm("r1");

		for (i = 0; i < sizeof(evict); i += 32)
			(void)e[i];
		r0 = 0xf1; r1 = 0;
		asm volatile(".arch_extension sec\n\tmcr p15, 0, %1, c7, c5, 0\n\tdsb\n\tisb\n\tsmc #0"
			     : "+r"(r0), "+r"(r1) : : "r2", "r3", "r12", "lr", "memory");
		res = r1;
	}
	pr_alert("montest: patched call returned %#x\n", res);
}

static int __init t_init(void)
{
	void __iomem *wdt = ioremap(0xf8a2c000, SZ_4K);

	if (!wdt)
		return -ENOMEM;
	if (step || nrd) {	/* reset in 20 s if this hangs */
		writel(0x1acce551, wdt + 0xc00);
		writel(10 * 24000000, wdt);
		writel(3, wdt + 8);
	}
	smp_call_function_single(0, on_cpu0, NULL, 1);
	if (step || nrd)
		writel(0, wdt + 8);
	iounmap(wdt);
	return -EAGAIN;
}
module_init(t_init);
MODULE_LICENSE("GPL");
