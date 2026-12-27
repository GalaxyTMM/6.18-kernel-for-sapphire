// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SM6225 Oplus levelprotect watermark guard (5.5 GiB RAM + MGLRU).
 * Gently raises MGLRU high watermark for foreground cushion without triggering
 * excessive direct reclaim stalls. Safe in recovery mode.
 */
#define pr_fmt(fmt) "oplus_levelprotect: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <trace/hooks/vmscan.h>
#include <soc/oplus/boot/boot_mode.h>
#include "../oplus_mem_root.h"

/* Conservative 16 MiB MGLRU cushion for 5.5 GiB RAM (configurable via /proc) */
static atomic_t lp_enable = ATOMIC_INIT(1);
static atomic_t lp_boost_kb = ATOMIC_INIT(16384);
static atomic64_t lp_hits = ATOMIC64_INIT(0);
static struct proc_dir_entry *lp_dir;

static void lp_mglru_zone_mark(void *unused, struct zone *zone, unsigned long *size)
{
	unsigned long boost_pages;

	if (!atomic_read(&lp_enable) || !zone || !size)
		return;
	if (!populated_zone(zone))
		return;

	boost_pages = (unsigned long)atomic_read(&lp_boost_kb) >> (PAGE_SHIFT - 10);
	if (boost_pages && *size < zone_managed_pages(zone) / 4) {
		*size += boost_pages;
		atomic64_inc(&lp_hits);
	}
}

static ssize_t lp_enable_write(struct file *file, const char __user *buf,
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
	atomic_set(&lp_enable, val ? 1 : 0);
	return count;
}

static int lp_enable_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&lp_enable));
	return 0;
}

static int lp_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, lp_enable_show, NULL);
}

static const struct proc_ops lp_enable_ops = {
	.proc_open	= lp_enable_open,
	.proc_read	= seq_read,
	.proc_write	= lp_enable_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t lp_boost_write(struct file *file, const char __user *buf,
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
	val = clamp(val, 0, 131072); /* max 128 MiB */
	atomic_set(&lp_boost_kb, val);
	return count;
}

static int lp_boost_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&lp_boost_kb));
	return 0;
}

static int lp_boost_open(struct inode *inode, struct file *file)
{
	return single_open(file, lp_boost_show, NULL);
}

static const struct proc_ops lp_boost_ops = {
	.proc_open	= lp_boost_open,
	.proc_read	= seq_read,
	.proc_write	= lp_boost_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int lp_stats_show(struct seq_file *m, void *v)
{
	seq_printf(m, "enable=%d boost_kb=%d hits=%lld\n",
		   atomic_read(&lp_enable),
		   atomic_read(&lp_boost_kb),
		   (long long)atomic64_read(&lp_hits));
	return 0;
}

static int lp_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, lp_stats_show, NULL);
}

static const struct proc_ops lp_stats_ops = {
	.proc_open	= lp_stats_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_levelprotect_init(void)
{
	struct proc_dir_entry *root = oplus_mem_proc_root();
	int ret;

	if (root) {
		lp_dir = proc_mkdir("levelprotect", root);
		if (lp_dir) {
			proc_create("enable", 0664, lp_dir, &lp_enable_ops);
			proc_create("boost_kb", 0664, lp_dir, &lp_boost_ops);
			proc_create("stats", 0444, lp_dir, &lp_stats_ops);
		}
	}

	if (oplus_is_recovery_mode())
		return 0;

	ret = register_trace_android_vh_mm_get_zone_mark_mglru(lp_mglru_zone_mark, NULL);
	if (ret)
		pr_err("mm_get_zone_mark_mglru hook failed: %d\n", ret);
	return 0;
}
late_initcall(oplus_levelprotect_init);

MODULE_DESCRIPTION("Oplus levelprotect MGLRU guard built-in for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
