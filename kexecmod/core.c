/*
 * Soft-kexec for the NTT Docomo TT01 (Hi3798CV200).
 *
 * Loaded (insmod) from an already-rooted+permissive Android kernel
 * (CVE-2019-2215, see exploit/le1x.c). Does NOT use the kernel's KEXEC
 * subsystem (CONFIG_KEXEC is not set on the stock kernel) -- instead it:
 *   1. copies an embedded standalone arm32 zImage + DTB into freshly
 *      allocated, physically contiguous RAM (never touching eMMC/NAND),
 *   2. builds a tiny physical trampoline that sets up the Linux ARM zImage
 *      boot-protocol registers (r0=0, r1=~0, r2=dtb phys) and jumps,
 *   3. parks secondary CPUs and calls the stock kernel's own soft_restart()
 *      (used internally for machine_restart(); not EXPORT_SYMBOL'd, so we
 *      call it through the real address recovered offline from kfull.elf --
 *      see findings.md "SELinux disable primitive located", same technique,
 *      same kernel image, no KASLR). soft_restart() itself does the
 *      MMU-disable + branch-to-physical that a real kexec would do.
 *
 * do_jump=0 (default): stage the payload, print addresses, and stay loaded
 *   so the result can be sanity-checked (dmesg, /proc/iomem) and rmmod'd.
 *   NOTHING IRREVERSIBLE HAPPENS.
 * do_jump=1: same staging, then actually parks CPUs and jumps. No return.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/gfp.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <asm/cacheflush.h>

extern u8 zimage_data[], zimage_data_end[];
extern u8 dtb_data[], dtb_data_end[];
extern u8 tramp_start[], tramp_end[];
extern u32 tramp_src[], tramp_dst[], tramp_len[], tramp_dtb[];

/* Where the trampoline copies the zImage (must be below 128 MiB, see blobs.S). */
static ulong load_addr = 0x02000000;
module_param(load_addr, ulong, 0444);
MODULE_PARM_DESC(load_addr, "physical address the zImage is copied to before running it");

static int do_jump = 0;
module_param(do_jump, int, 0444);
MODULE_PARM_DESC(do_jump, "0=stage only (safe, default), 1=stage and jump (irreversible)");

/* soft_restart() is internal to the stock kernel (not EXPORT_SYMBOL'd).
 * Address recovered offline from the memory-dumped kernel image
 * (kfull.elf): `a010c7e4 T soft_restart`, relative_base 0xA0008000,
 * no KASLR -> stable across reboots on this exact device/build. */
static void (*soft_restart_fn)(unsigned long) = (void *)0xa010c7e4;

static void *zbuf, *dbuf, *tbuf;
static size_t zsize, dsize;

static void free_all(void)
{
	if (zbuf) free_pages_exact(zbuf, zsize);
	if (dbuf) free_pages_exact(dbuf, dsize);
	if (tbuf) free_pages_exact(tbuf, PAGE_SIZE);
	zbuf = dbuf = tbuf = NULL;
}

static int __init kexec_tt01_init(void)
{
	unsigned long zphys, dphys, tphys;
	size_t tsize = tramp_end - tramp_start;
	u32 *t;

	zsize = zimage_data_end - zimage_data;
	dsize = dtb_data_end - dtb_data;
	pr_alert("kexec_tt01: zImage=%zu bytes, dtb=%zu bytes, do_jump=%d\n",
		 zsize, dsize, do_jump);

	zbuf = alloc_pages_exact(zsize, GFP_KERNEL);
	dbuf = alloc_pages_exact(dsize, GFP_KERNEL);
	tbuf = alloc_pages_exact(PAGE_SIZE, GFP_KERNEL);
	if (!zbuf || !dbuf || !tbuf) {
		pr_err("kexec_tt01: alloc_pages_exact failed (zbuf=%p dbuf=%p tbuf=%p)\n",
		       zbuf, dbuf, tbuf);
		free_all();
		return -ENOMEM;
	}

	memcpy(zbuf, zimage_data, zsize);
	memcpy(dbuf, dtb_data, dsize);

	zphys = virt_to_phys(zbuf);
	dphys = virt_to_phys(dbuf);
	tphys = virt_to_phys(tbuf);

	/* The copy must not overwrite its own source or the trampoline. */
	if ((zphys < load_addr + zsize && load_addr < zphys + zsize) ||
	    (tphys < load_addr + zsize && load_addr < tphys + PAGE_SIZE) ||
	    load_addr + zsize > 0x08000000) {
		pr_err("kexec_tt01: load_addr 0x%lx overlaps zImage 0x%lx/tramp 0x%lx or is above 128MiB\n",
		       load_addr, zphys, tphys);
		free_all();
		return -EBUSY;
	}

	memcpy(tbuf, tramp_start, tsize);
	t = tbuf;
	t[tramp_src - (u32 *)tramp_start] = (u32)zphys;
	t[tramp_dst - (u32 *)tramp_start] = (u32)load_addr;
	t[tramp_len - (u32 *)tramp_start] = (u32)ALIGN(zsize, 4);
	t[tramp_dtb - (u32 *)tramp_start] = (u32)dphys;

	flush_icache_range((unsigned long)zbuf, (unsigned long)zbuf + zsize);
	flush_icache_range((unsigned long)dbuf, (unsigned long)dbuf + dsize);
	flush_icache_range((unsigned long)tbuf, (unsigned long)tbuf + PAGE_SIZE);

	pr_alert("kexec_tt01: staged. zImage phys=0x%lx dtb phys=0x%lx tramp phys=0x%lx -> copied to 0x%lx\n",
		 zphys, dphys, tphys, load_addr);
	pr_alert("kexec_tt01: soft_restart@%px (hardcoded 0xa010c7e4, kfull.elf)\n",
		 soft_restart_fn);

	if (!do_jump) {
		pr_alert("kexec_tt01: dry-run (do_jump=0). Nothing committed; "
			 "rmmod frees the staged buffers. Reload with "
			 "do_jump=1 to actually jump.\n");
		return 0;
	}

	pr_alert("kexec_tt01: do_jump=1 -- parking secondary CPUs, this is the point of no return.\n");
	mdelay(200);
	cpu_down(1);
	cpu_down(2);
	cpu_down(3);
	mdelay(50);
	pr_alert("kexec_tt01: jumping to soft_restart(0x%lx) now.\n", tphys);
	mdelay(50);

	soft_restart_fn(tphys);

	/* Should never get here. */
	pr_err("kexec_tt01: soft_restart returned?! something is very wrong.\n");
	return 0;
}

static void __exit kexec_tt01_exit(void)
{
	free_all();
	pr_alert("kexec_tt01: unloaded, staged buffers freed (no jump happened)\n");
}

module_init(kexec_tt01_init);
module_exit(kexec_tt01_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TT01 (Hi3798CV200) soft-kexec: boot a standalone arm32 kernel without CONFIG_KEXEC");
