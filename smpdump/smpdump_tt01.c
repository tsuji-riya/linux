/*
 * Read-only: dump the stock kernel's vendor SMP bring-up code so the
 * upstream kernel can reimplement it. For each symbol, hex-dump its code
 * and, for every word that points into the kernel image, the word it
 * points to (literal pools -> globals such as ioremapped register bases).
 * Never writes anything; returns -EAGAIN so the module does not stay loaded.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kallsyms.h>

static const char *const names[] = {
	"hi3798cv2x_boot_secondary", "slave_cores_power_up",
	"hi3798cv2x_secondary_startup", "hi3798cv2x_secondary_init",
	"set_scu_boot_addr", "hi3798cv2x_cpu_die", "write_pen_release",
	"pen", "hi3798cv2x_smp_init_cpus", "hi3798cv2x_smp_prepare_cpus",
	"hi3798cv2x_smp_ops", "set_smp_ops_by_method", "hi3798cv2x_map_io",
	"hi3798cv2x_restart",
};

static int __init smpdump_init(void)
{
	int i, j;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		unsigned long a = kallsyms_lookup_name(names[i]);
		u32 *p = (u32 *)a;

		pr_alert("smpdump: SYM %s %08lx\n", names[i], a);
		if (!a)
			continue;
		for (j = 0; j < 128; j++) {
			u32 w = p[j];

			if (w >= 0xa0008000 && w < 0xa2808000 && !(w & 3))
				pr_alert("smpdump: %08lx %08x -> %08x\n",
					 a + 4 * j, w, *(u32 *)w);
			else
				pr_alert("smpdump: %08lx %08x\n", a + 4 * j, w);
		}
	}
	return -EAGAIN;
}

module_init(smpdump_init);
MODULE_LICENSE("GPL");
