/* Copy a physical range (default: the arm64 kernel's ramoops area) to a file. */
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/vmalloc.h>
#include <linux/highmem.h>
#include <linux/mm.h>

static ulong addr = 0x7c300000;
static ulong size = 0x100000;
static char *out = "/data/local/tmp/ramoops.bin";
module_param(addr, ulong, 0);
module_param(size, ulong, 0);
module_param(out, charp, 0);

static int __init ramdump_init(void)
{
	void *buf = vmalloc(size);
	struct file *f;
	ulong off;
	int ret = -ENOMEM;

	if (!buf)
		goto out;
	/* the range is System RAM (highmem) under Android: read it page by page */
	if (!pfn_valid(addr >> PAGE_SHIFT)) {	/* outside Android's RAM (mem=) */
		void __iomem *io = ioremap(addr, size);

		if (!io)
			goto out;
		memcpy_fromio(buf, io, size);
		iounmap(io);
	} else for (off = 0; off < size; off += PAGE_SIZE) {
		void *p = kmap(pfn_to_page((addr + off) >> PAGE_SHIFT));

		memcpy(buf + off, p, PAGE_SIZE);
		kunmap(pfn_to_page((addr + off) >> PAGE_SHIFT));
	}
	f = filp_open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	ret = PTR_ERR_OR_ZERO(f);
	if (ret)
		goto out;
	ret = kernel_write(f, buf, size, 0);
	filp_close(f, NULL);
	pr_alert("ramdump_tt01: %#lx+%#lx -> %s: %d\n", addr, size, out, ret);
	ret = -EAGAIN;	/* nothing to keep loaded */
out:
	vfree(buf);
	return ret;
}
module_init(ramdump_init);
MODULE_LICENSE("GPL");
