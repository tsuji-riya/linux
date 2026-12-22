/* Bare-metal smoke test: soft-kexec to a tiny ARM blob that blinks the
 * TT01 status LED (gpio98/99 on gpio12 @ 0xf8b2c000) via direct register
 * writes, with NO Linux boot at all. Proves (or disproves) the jump
 * mechanism (soft_restart @ real address from kfull.elf) in isolation
 * from zImage/DTB/clock-tree complexity. do_jump=0 is a safe dry-run. */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/gfp.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <asm/cacheflush.h>

extern u8 led_data[], led_data_end[];

static int do_jump = 0;
module_param(do_jump, int, 0444);

static void (*soft_restart_fn)(unsigned long) = (void *)0xa010c7e4;

static u32 tramp_template[8] = {
	0xe3a00000, 0xe3e01000, 0xe59f2008, 0xe59ff008,
	0xe1a00000, 0xe1a00000, 0x00000000, 0x00000000,
};

static void *lbuf, *tbuf;
static size_t lsize;

static void free_all(void)
{
	if (lbuf) free_pages_exact(lbuf, lsize);
	if (tbuf) free_pages_exact(tbuf, PAGE_SIZE);
	lbuf = tbuf = NULL;
}

static int __init ledtest_init(void)
{
	unsigned long lphys, tphys;
	u32 tramp[8];

	lsize = led_data_end - led_data;
	pr_alert("ledtest_tt01: led.bin=%zu bytes, do_jump=%d\n", lsize, do_jump);

	lbuf = alloc_pages_exact(lsize, GFP_KERNEL);
	tbuf = alloc_pages_exact(PAGE_SIZE, GFP_KERNEL);
	if (!lbuf || !tbuf) {
		pr_err("ledtest_tt01: alloc failed\n");
		free_all();
		return -ENOMEM;
	}
	memcpy(lbuf, led_data, lsize);

	lphys = virt_to_phys(lbuf);
	tphys = virt_to_phys(tbuf);

	memcpy(tramp, tramp_template, sizeof(tramp));
	tramp[6] = 0; /* r2: unused by led.bin */
	tramp[7] = (u32)lphys;
	memcpy(tbuf, tramp, sizeof(tramp));

	flush_icache_range((unsigned long)lbuf, (unsigned long)lbuf + lsize);
	flush_icache_range((unsigned long)tbuf, (unsigned long)tbuf + PAGE_SIZE);

	pr_alert("ledtest_tt01: staged. led phys=0x%lx tramp phys=0x%lx\n", lphys, tphys);

	if (!do_jump) {
		pr_alert("ledtest_tt01: dry-run (do_jump=0). rmmod to free.\n");
		return 0;
	}

	pr_alert("ledtest_tt01: do_jump=1 -- parking secondary CPUs, point of no return.\n");
	mdelay(200);
	cpu_down(1);
	cpu_down(2);
	cpu_down(3);
	mdelay(50);
	pr_alert("ledtest_tt01: jumping to soft_restart(0x%lx) now.\n", tphys);
	mdelay(50);

	soft_restart_fn(tphys);

	pr_err("ledtest_tt01: soft_restart returned?!\n");
	return 0;
}

static void __exit ledtest_exit(void)
{
	free_all();
	pr_alert("ledtest_tt01: unloaded\n");
}

module_init(ledtest_init);
module_exit(ledtest_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TT01 soft-kexec LED blink smoke test");
