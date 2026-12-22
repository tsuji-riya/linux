#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
static int __init hello_init(void) { printk(KERN_ALERT "tt01-probe: loaded, jiffies=%lu\n", jiffies); return 0; }
static void __exit hello_exit(void) { printk(KERN_ALERT "tt01-probe: unloaded\n"); }
module_init(hello_init);
module_exit(hello_exit);
MODULE_LICENSE("GPL");
