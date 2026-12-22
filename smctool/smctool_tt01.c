/*
 * Read-only probe of the TrustedCore monitor's SMC 0xF7 handler
 * ("ldm ip, {r0-r6}" in monitor mode, ip = caller's r12): prints the
 * seven words it returns for each address. Fails the load on purpose.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/irqflags.h>

static unsigned long addrs[16];
static int naddrs;
module_param_array(addrs, ulong, &naddrs, 0);

static noinline void smc_f7(unsigned long addr, u32 out[7])
{
	register u32 r0 asm("r0") = 0xf7;
	register u32 r1 asm("r1"), r2 asm("r2"), r3 asm("r3");
	register u32 r4 asm("r4"), r5 asm("r5"), r6 asm("r6");
	register u32 r12 asm("r12") = addr;

	asm volatile(".arch_extension sec\n\tsmc #0"
		     : "+r"(r0), "=r"(r1), "=r"(r2), "=r"(r3), "=r"(r4), "=r"(r5), "=r"(r6), "+r"(r12)
		     : : "memory", "lr");
	out[0] = r0; out[1] = r1; out[2] = r2; out[3] = r3;
	out[4] = r4; out[5] = r5; out[6] = r6;
}

static int __init smctool_init(void)
{
	unsigned long flags;
	u32 w[7];
	int i;

	for (i = 0; i < naddrs; i++) {
		local_irq_save(flags);
		smc_f7(addrs[i], w);
		local_irq_restore(flags);
		pr_alert("smctool: %08lx: %08x %08x %08x %08x %08x %08x %08x\n",
			 addrs[i], w[0], w[1], w[2], w[3], w[4], w[5], w[6]);
	}
	return -EAGAIN;
}
module_init(smctool_init);
MODULE_LICENSE("GPL");
