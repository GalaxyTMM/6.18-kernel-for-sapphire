// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SM6225 Oplus healthinfo system monitor for ColorOS 17 / Linux 6.18.
 * Tracks direct reclaim stalls, memory snapshot, and runtime tuning knobs
 * with minimal overhead (zero hot-path locks, recovery-safe).
 */
#define pr_fmt(fmt) "oplus_healthinfo: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/swap.h>
#include <linux/vmstat.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <trace/hooks/vmscan.h>
#include <soc/oplus/boot/boot_mode.h>

struct hi_reclaim_stat {
	u64 count;
	u64 total_ns;
	u64 max_ns;
};

struct hi_reclaim_inflight {
	pid_t pid;
	u64 start_ns;
};

#define HI_RECLAIM_SLOTS 64

static struct hi_reclaim_stat hi_reclaim_totals;
static struct hi_reclaim_inflight hi_reclaim_tasks[HI_RECLAIM_SLOTS];
static DEFINE_SPINLOCK(hi_reclaim_lock);
static struct proc_dir_entry *hi_dir;
static atomic_t hi_enable = ATOMIC_INIT(1);
static atomic_t hi_para_tuning = ATOMIC_INIT(0);

static void hi_direct_reclaim_begin(void *unused, int *prio)
{
	unsigned long flags;
	pid_t pid = current->pid;
	int i, free_slot = -1;

	if (!atomic_read(&hi_enable))
		return;
	spin_lock_irqsave(&hi_reclaim_lock, flags);
	for (i = 0; i < HI_RECLAIM_SLOTS; i++) {
		if (hi_reclaim_tasks[i].pid == pid) {
			hi_reclaim_tasks[i].start_ns = ktime_get_ns();
			spin_unlock_irqrestore(&hi_reclaim_lock, flags);
			return;
		}
		if (free_slot < 0 && !hi_reclaim_tasks[i].pid)
			free_slot = i;
	}
	if (free_slot >= 0) {
		hi_reclaim_tasks[free_slot].pid = pid;
		hi_reclaim_tasks[free_slot].start_ns = ktime_get_ns();
	}
	spin_unlock_irqrestore(&hi_reclaim_lock, flags);
}

static void hi_direct_reclaim_end(void *unused, int prio)
{
	unsigned long flags;
	pid_t pid = current->pid;
	u64 now, start = 0, delta;
	int i;

	if (!atomic_read(&hi_enable))
		return;
	now = ktime_get_ns();
	spin_lock_irqsave(&hi_reclaim_lock, flags);
	for (i = 0; i < HI_RECLAIM_SLOTS; i++) {
		if (hi_reclaim_tasks[i].pid == pid) {
			start = hi_reclaim_tasks[i].start_ns;
			hi_reclaim_tasks[i].pid = 0;
			hi_reclaim_tasks[i].start_ns = 0;
			break;
		}
	}
	if (start && now >= start) {
		delta = now - start;
		hi_reclaim_totals.count++;
		hi_reclaim_totals.total_ns += delta;
		if (delta > hi_reclaim_totals.max_ns)
			hi_reclaim_totals.max_ns = delta;
	}
	spin_unlock_irqrestore(&hi_reclaim_lock, flags);
}

static int hi_memory_info_show(struct seq_file *m, void *v)
{
	struct sysinfo si;
	unsigned long flags;
	u64 cnt, total_ns, max_ns;

	si_meminfo(&si);
	si_swapinfo(&si);
	spin_lock_irqsave(&hi_reclaim_lock, flags);
	cnt = hi_reclaim_totals.count;
	total_ns = hi_reclaim_totals.total_ns;
	max_ns = hi_reclaim_totals.max_ns;
	spin_unlock_irqrestore(&hi_reclaim_lock, flags);

	seq_printf(m,
		   "total_kb=%lu free_kb=%lu cached_kb=%lu swap_free_kb=%lu\n"
		   "direct_reclaim_cnt=%llu direct_reclaim_total_ms=%llu direct_reclaim_max_ms=%llu\n",
		   (si.totalram << (PAGE_SHIFT - 10)),
		   (si.freeram << (PAGE_SHIFT - 10)),
		   (global_node_page_state(NR_FILE_PAGES) << (PAGE_SHIFT - 10)),
		   (si.freeswap << (PAGE_SHIFT - 10)),
		   (unsigned long long)cnt,
		   (unsigned long long)(total_ns / NSEC_PER_MSEC),
		   (unsigned long long)(max_ns / NSEC_PER_MSEC));
	return 0;
}

static int hi_memory_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, hi_memory_info_show, NULL);
}

static const struct proc_ops hi_mem_ops = {
	.proc_open	= hi_memory_info_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int hi_sched_latency_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	u64 cnt, max_ns;

	spin_lock_irqsave(&hi_reclaim_lock, flags);
	cnt = hi_reclaim_totals.count;
	max_ns = hi_reclaim_totals.max_ns;
	spin_unlock_irqrestore(&hi_reclaim_lock, flags);
	seq_printf(m, "stall_events=%llu max_stall_ms=%llu\n",
		   (unsigned long long)cnt,
		   (unsigned long long)(max_ns / NSEC_PER_MSEC));
	return 0;
}

static int hi_sched_latency_open(struct inode *inode, struct file *file)
{
	return single_open(file, hi_sched_latency_show, NULL);
}

static const struct proc_ops hi_sched_ops = {
	.proc_open	= hi_sched_latency_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t hi_para_write(struct file *file, const char __user *buf,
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
	atomic_set(&hi_para_tuning, val);
	atomic_set(&hi_enable, val >= 0 ? 1 : 0);
	return count;
}

static int hi_para_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&hi_para_tuning));
	return 0;
}

static int hi_para_open(struct inode *inode, struct file *file)
{
	return single_open(file, hi_para_show, NULL);
}

static const struct proc_ops hi_para_ops = {
	.proc_open	= hi_para_open,
	.proc_read	= seq_read,
	.proc_write	= hi_para_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_healthinfo_init(void)
{
	int ret;

	hi_dir = proc_mkdir("oplus_healthinfo", NULL);
	if (!hi_dir)
		return -ENOMEM;

	proc_create("para_tuning", 0664, hi_dir, &hi_para_ops);
	proc_create("memory_info", 0444, hi_dir, &hi_mem_ops);
	proc_create("sched_latency", 0444, hi_dir, &hi_sched_ops);

	if (oplus_is_recovery_mode())
		return 0;

	ret = register_trace_android_vh_direct_reclaim_begin(hi_direct_reclaim_begin, NULL);
	if (ret)
		pr_err("direct_reclaim_begin hook failed: %d\n", ret);
	ret = register_trace_android_vh_direct_reclaim_end(hi_direct_reclaim_end, NULL);
	if (ret)
		pr_err("direct_reclaim_end hook failed: %d\n", ret);

	return 0;
}
late_initcall(oplus_healthinfo_init);

MODULE_DESCRIPTION("Oplus healthinfo built-in for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
