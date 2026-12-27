// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SM6225 Oplus midas v2 performance/scene middleware for Linux 6.18.
 * Low-overhead proc interface bridging userspace scene/power hints to frame_boost
 * without tracing bloat. Safe in recovery/charger modes.
 */
#define pr_fmt(fmt) "oplus_midas: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <soc/oplus/boot/boot_mode.h>
#include <soc/oplus/frame_boost_api.h>

static struct proc_dir_entry *midas_dir;
static atomic_t midas_enabled = ATOMIC_INIT(1);
static atomic_t midas_scene = ATOMIC_INIT(0);
static atomic_t midas_perf_level = ATOMIC_INIT(0);
static atomic64_t midas_events = ATOMIC64_INIT(0);
static ktime_t midas_last_ts;
static DEFINE_SPINLOCK(midas_lock);

void oplus_midas_report_scene(unsigned int scene)
{
	unsigned long flags;

	if (!atomic_read(&midas_enabled))
		return;
	atomic_set(&midas_scene, (int)scene);
	atomic64_inc(&midas_events);
	spin_lock_irqsave(&midas_lock, flags);
	midas_last_ts = ktime_get();
	spin_unlock_irqrestore(&midas_lock, flags);

#if IS_ENABLED(CONFIG_OPLUS_FRAME_BOOST)
	oplus_fbg_notify_scene(scene);
#endif
}
EXPORT_SYMBOL_GPL(oplus_midas_report_scene);

static ssize_t midas_enable_write(struct file *file, const char __user *buf,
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
	atomic_set(&midas_enabled, val ? 1 : 0);
	return count;
}

static int midas_enable_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&midas_enabled));
	return 0;
}

static int midas_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, midas_enable_show, NULL);
}

static const struct proc_ops midas_enable_ops = {
	.proc_open	= midas_enable_open,
	.proc_read	= seq_read,
	.proc_write	= midas_enable_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t midas_scene_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	char kbuf[32];
	unsigned int val;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtouint(strim(kbuf), 0, &val))
		return -EINVAL;
	oplus_midas_report_scene(val);
	return count;
}

static int midas_scene_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", (unsigned int)atomic_read(&midas_scene));
	return 0;
}

static int midas_scene_open(struct inode *inode, struct file *file)
{
	return single_open(file, midas_scene_show, NULL);
}

static const struct proc_ops midas_scene_ops = {
	.proc_open	= midas_scene_open,
	.proc_read	= seq_read,
	.proc_write	= midas_scene_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t midas_perf_write(struct file *file, const char __user *buf,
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
	val = clamp(val, 0, 100);
	atomic_set(&midas_perf_level, val);
#if IS_ENABLED(CONFIG_OPLUS_FRAME_BOOST)
	if (!oplus_is_recovery_mode())
		fbg_set_stune_boost(val, 0, 0);
#endif
	return count;
}

static int midas_perf_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&midas_perf_level));
	return 0;
}

static int midas_perf_open(struct inode *inode, struct file *file)
{
	return single_open(file, midas_perf_show, NULL);
}

static const struct proc_ops midas_perf_ops = {
	.proc_open	= midas_perf_open,
	.proc_read	= seq_read,
	.proc_write	= midas_perf_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int midas_stats_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	s64 last_ms;

	spin_lock_irqsave(&midas_lock, flags);
	last_ms = ktime_to_ms(midas_last_ts);
	spin_unlock_irqrestore(&midas_lock, flags);

	seq_printf(m, "version=2 enabled=%d scene=%#x perf_level=%d events=%lld last_ms=%lld\n",
		   atomic_read(&midas_enabled),
		   (unsigned int)atomic_read(&midas_scene),
		   atomic_read(&midas_perf_level),
		   (long long)atomic64_read(&midas_events),
		   (long long)last_ms);
	return 0;
}

static int midas_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, midas_stats_show, NULL);
}

static const struct proc_ops midas_stats_ops = {
	.proc_open	= midas_stats_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_midas_init(void)
{
	midas_dir = proc_mkdir("oplus_midas", NULL);
	if (!midas_dir)
		return -ENOMEM;

	proc_create("enable", 0664, midas_dir, &midas_enable_ops);
	proc_create("scene", 0664, midas_dir, &midas_scene_ops);
	proc_create("perf_state", 0664, midas_dir, &midas_perf_ops);
	proc_create("stats", 0444, midas_dir, &midas_stats_ops);
	return 0;
}
late_initcall(oplus_midas_init);

MODULE_DESCRIPTION("Oplus midas v2 middleware built-in for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
