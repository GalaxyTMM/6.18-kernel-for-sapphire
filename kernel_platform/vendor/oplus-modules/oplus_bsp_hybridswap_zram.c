// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus hybridswap_zram companion module for SM6225 (5.5 GiB RAM) / Linux 6.18.
 * Works alongside modular zram.ko + zsmalloc.ko and oplus_bsp_zram_opt.ko
 * without modifying stock GKI zram ABI or breaking recovery without vendor_dlkm.
 */
#define pr_fmt(fmt) "oplus_hybridswap_zram: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/swap.h>
#include <linux/vmstat.h>
#include <linux/string.h>

extern struct proc_dir_entry *oplus_mem_proc_root(void);

static struct proc_dir_entry *hs_dir;
static atomic_t hs_enable = ATOMIC_INIT(1);
static atomic_t hs_swapd_pid = ATOMIC_INIT(0);
static atomic_t hs_mem_avail_pct = ATOMIC_INIT(20);
static atomic_t hs_zram_wm_ratio = ATOMIC_INIT(30);

static ssize_t hs_enable_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	char kbuf[16];
	int val;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtoint(strim(kbuf), 0, &val))
		return -EINVAL;
	atomic_set(&hs_enable, val ? 1 : 0);
	return count;
}

static int hs_enable_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&hs_enable));
	return 0;
}

static int hs_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, hs_enable_show, NULL);
}

static const struct proc_ops hs_enable_ops = {
	.proc_open	= hs_enable_open,
	.proc_read	= seq_read,
	.proc_write	= hs_enable_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int hs_stat_show(struct seq_file *m, void *v)
{
	struct sysinfo si;

	si_meminfo(&si);
	si_swapinfo(&si);
	seq_printf(m,
		   "hybridswap_enable=%d\n"
		   "swapd_pid=%d\n"
		   "mem_avail_pct=%d\n"
		   "zram_wm_ratio=%d\n"
		   "swap_total_kb=%lu swap_free_kb=%lu\n"
		   "free_ram_kb=%lu\n",
		   atomic_read(&hs_enable),
		   atomic_read(&hs_swapd_pid),
		   atomic_read(&hs_mem_avail_pct),
		   atomic_read(&hs_zram_wm_ratio),
		   (si.totalswap << (PAGE_SHIFT - 10)),
		   (si.freeswap << (PAGE_SHIFT - 10)),
		   (si.freeram << (PAGE_SHIFT - 10)));
	return 0;
}

static int hs_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, hs_stat_show, NULL);
}

static const struct proc_ops hs_stat_ops = {
	.proc_open	= hs_stat_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t hs_wm_write(struct file *file, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	char kbuf[16];
	int val;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtoint(strim(kbuf), 0, &val))
		return -EINVAL;
	atomic_set(&hs_zram_wm_ratio, clamp(val, 5, 80));
	return count;
}

static int hs_wm_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&hs_zram_wm_ratio));
	return 0;
}

static int hs_wm_open(struct inode *inode, struct file *file)
{
	return single_open(file, hs_wm_show, NULL);
}

static const struct proc_ops hs_wm_ops = {
	.proc_open	= hs_wm_open,
	.proc_read	= seq_read,
	.proc_write	= hs_wm_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_hybridswap_zram_init(void)
{
	struct proc_dir_entry *root = oplus_mem_proc_root();

	if (!root)
		return -ENOMEM;

	hs_dir = proc_mkdir("hybridswap", root);
	if (hs_dir) {
		proc_create("hybridswap_enable", 0664, hs_dir, &hs_enable_ops);
		proc_create("eswap_stat", 0444, hs_dir, &hs_stat_ops);
		proc_create("zram_wm_ratio", 0664, hs_dir, &hs_wm_ops);
	}
	return 0;
}

static void __exit oplus_hybridswap_zram_exit(void)
{
	if (hs_dir)
		proc_remove(hs_dir);
}

module_init(oplus_hybridswap_zram_init);
module_exit(oplus_hybridswap_zram_exit);

MODULE_DESCRIPTION("Oplus hybridswap_zram companion for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
MODULE_IMPORT_NS("MINIDUMP");
MODULE_SOFTDEP("pre: zsmalloc zram oplus_bsp_zram_opt");
