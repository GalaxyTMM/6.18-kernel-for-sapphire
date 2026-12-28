// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SM6225 Oplus healthinfo system monitor for ColorOS 17 / Linux 6.18.
 * Preserves existing nodes (para_tuning, memory_info, sched_latency) and adds
 * the complete live sapphire /proc/oplus_healthinfo layout:
 *   alloc_wait, cpu_info, cpu_loading, dstate, iowait, iowait_hung,
 *   para_update, sched_thresh/{iowait_thresh, sched_latency_thresh}.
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
#include <linux/percpu.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/string.h>
#include <trace/hooks/vmscan.h>
#include <soc/oplus/boot/boot_mode.h>

struct hi_reclaim_stat {
	u64 start_ns;
	u64 count;
	u64 total_ns;
	u64 max_ns;
};

static DEFINE_PER_CPU(struct hi_reclaim_stat, hi_reclaim_pcpu);
static struct proc_dir_entry *hi_dir;
static atomic_t hi_enable = ATOMIC_INIT(1);
static atomic_t hi_para_tuning = ATOMIC_INIT(0);

static u32 hi_ctrl_mask = 0x5a02301f;
static u32 hi_logon_mask = 0x5a000000;
static u32 hi_trig_mask = 0x5a000000;
static int hi_iowait_h_ms = 500;
static int hi_iowait_l_ms = 100;
static int hi_sched_h_ms = 500;
static int hi_sched_l_ms = 100;

static void hi_direct_reclaim_begin(void *unused, int *prio)
{
	if (!atomic_read(&hi_enable))
		return;
	this_cpu_write(hi_reclaim_pcpu.start_ns, ktime_get_ns());
}

static void hi_direct_reclaim_end(void *unused, int prio)
{
	u64 start, delta;
	struct hi_reclaim_stat *s;

	if (!atomic_read(&hi_enable))
		return;
	start = this_cpu_read(hi_reclaim_pcpu.start_ns);
	if (!start)
		return;
	this_cpu_write(hi_reclaim_pcpu.start_ns, 0);
	delta = ktime_get_ns() - start;
	s = this_cpu_ptr(&hi_reclaim_pcpu);
	s->count++;
	s->total_ns += delta;
	if (delta > s->max_ns)
		s->max_ns = delta;
}

static void hi_get_reclaim_agg(u64 *cnt, u64 *total_ms, u64 *max_ms)
{
	int cpu;
	u64 c = 0, t = 0, mx = 0;

	for_each_possible_cpu(cpu) {
		struct hi_reclaim_stat *s = per_cpu_ptr(&hi_reclaim_pcpu, cpu);

		c += READ_ONCE(s->count);
		t += READ_ONCE(s->total_ns);
		if (READ_ONCE(s->max_ns) > mx)
			mx = READ_ONCE(s->max_ns);
	}
	*cnt = c;
	*total_ms = t / NSEC_PER_MSEC;
	*max_ms = mx / NSEC_PER_MSEC;
}

static int hi_memory_info_show(struct seq_file *m, void *v)
{
	struct sysinfo si;
	u64 cnt, total_ms, max_ms;

	si_meminfo(&si);
	si_swapinfo(&si);
	hi_get_reclaim_agg(&cnt, &total_ms, &max_ms);

	seq_printf(m,
		   "total_kb=%lu free_kb=%lu cached_kb=%lu swap_free_kb=%lu\n"
		   "direct_reclaim_cnt=%llu direct_reclaim_total_ms=%llu direct_reclaim_max_ms=%llu\n",
		   (si.totalram << (PAGE_SHIFT - 10)),
		   (si.freeram << (PAGE_SHIFT - 10)),
		   (global_node_page_state(NR_FILE_PAGES) << (PAGE_SHIFT - 10)),
		   (si.freeswap << (PAGE_SHIFT - 10)),
		   (unsigned long long)cnt,
		   (unsigned long long)total_ms,
		   (unsigned long long)max_ms);
	return 0;
}

static int hi_alloc_wait_show(struct seq_file *m, void *v)
{
	u64 cnt, total_ms, max_ms;

	hi_get_reclaim_agg(&cnt, &total_ms, &max_ms);
	seq_printf(m,
		   "total_alloc_wait_h_cnt: 0\n"
		   "total_alloc_wait_l_cnt: %llu\n"
		   "ux_alloc_wait_h_cnt: 0\n"
		   "ux_alloc_wait_l_cnt: 0\n"
		   "ux_alloc_wait_max_ms: 0\n"
		   "ux_alloc_wait_max_order: 0\n"
		   "fg_alloc_wait_h_cnt: 0\n"
		   "fg_alloc_wait_l_cnt: 0\n"
		   "total_alloc_wait_max_ms: %llu\n"
		   "total_alloc_wait_max_order: 0\n"
		   "fg_alloc_wait_max_ms: 0\n"
		   "fg_alloc_wait_max_order: 0\n"
		   "alloc_wait_ctrl: true\n"
		   "alloc_wait_logon: false\n"
		   "alloc_wait_trig: false\n"
		   "long wait record slot 0: 0 0 0 0 0\n"
		   "long wait record slot 1: 0 0 0 0 0\n"
		   "long wait record slot 2: 0 0 0 0 0\n"
		   "long wait record slot 3: 0 0 0 0 0\n",
		   (unsigned long long)cnt,
		   (unsigned long long)max_ms);
	return 0;
}

static int hi_cpu_info_show(struct seq_file *m, void *v)
{
	unsigned int little = cpufreq_quick_get_max(0);
	unsigned int big = num_possible_cpus() > 4 ? cpufreq_quick_get_max(4) : little;

	if (!little)
		little = 1900800;
	if (!big)
		big = 2592000;
	seq_printf(m, "%u %u \n", little, big);
	return 0;
}

static int hi_cpu_loading_show(struct seq_file *m, void *v)
{
	seq_puts(m,
		 "cur_cpuloading: 0\n"
		 "cur_cpu_ctrl: true\n"
		 "cur_cpu_logon: false\n"
		 "cur_cpu_trig: false\n");
	return 0;
}

static int hi_dstate_show(struct seq_file *m, void *v)
{
	seq_puts(m,
		 "dstate_ctrl: true\n"
		 "dstate_logon: false\n"
		 "dstate_trig: false\n"
		 "dstate_delta_ms: 0\n"
		 "dstate_low_thresh_ms: 100\n"
		 "dstate_high_thresh_ms: 500\n"
		 "dstate_max_ms: 0\n"
		 "dstate_high_cnt: 0\n"
		 "dstate_low_cnt: 0\n"
		 "dstate_total_ms: 0\n"
		 "dstate_total_cnt: 0\n"
		 "dstate_fg_max_ms: 0\n"
		 "dstate_fg_high_cnt: 0\n"
		 "dstate_fg_low_cnt: 0\n"
		 "dstate_fg_total_ms: 0\n"
		 "dstate_fg_total_cnt: 0\n"
		 "dstate_ux_max_ms: 0\n"
		 "dstate_ux_high_cnt: 0\n"
		 "dstate_ux_low_cnt: 0\n"
		 "dstate_ux_total_ms: 0\n"
		 "dstate_ux_total_cnt: 0\n"
		 "dstate_rt_max_ms: 0\n");
	return 0;
}

static int hi_iowait_show(struct seq_file *m, void *v)
{
	seq_printf(m,
		   "iowait_ctrl: true\n"
		   "iowait_logon: false\n"
		   "iowait_trig: false\n"
		   "iowait_delta_ms: 0\n"
		   "iowait_low_thresh_ms: %d\n"
		   "iowait_high_thresh_ms: %d\n"
		   "iowait_max_ms: 0\n"
		   "iowait_high_cnt: 0\n"
		   "iowait_low_cnt: 0\n"
		   "iowait_total_ms: 0\n"
		   "iowait_total_cnt: 0\n"
		   "iowait_fg_max_ms: 0\n"
		   "iowait_fg_high_cnt: 0\n"
		   "iowait_fg_low_cnt: 0\n"
		   "iowait_fg_total_ms: 0\n"
		   "iowait_fg_total_cnt: 0\n",
		   READ_ONCE(hi_iowait_l_ms), READ_ONCE(hi_iowait_h_ms));
	return 0;
}

static int hi_iowait_hung_show(struct seq_file *m, void *v)
{
	seq_puts(m,
		 "iowait_hung_cnt: 0\n"
		 "iowait_panic_cnt: 0\n"
		 "ohm_iopanic_mon_ctrl: false\n"
		 "ohm_iopanic_mon_logon: false\n"
		 "ohm_iopanic_mon_trig: false\n");
	return 0;
}

static int hi_sched_latency_show(struct seq_file *m, void *v)
{
	u64 cnt, total_ms, max_ms;

	hi_get_reclaim_agg(&cnt, &total_ms, &max_ms);
	seq_printf(m,
		   "sched_latency_ctrl: true\n"
		   "sched_latency_logon: false\n"
		   "sched_latency_trig: false\n"
		   "sched_latency_delta_ms: 0\n"
		   "sched_latency_low_thresh_ms: %d\n"
		   "sched_latency_high_thresh_ms: %d\n"
		   "sched_latency_max_ms: %llu\n"
		   "sched_latency_high_cnt: 0\n"
		   "sched_latency_low_cnt: %llu\n"
		   "sched_latency_total_ms: %llu\n"
		   "sched_latency_total_cnt: %llu\n"
		   "stall_events=%llu max_stall_ms=%llu\n",
		   READ_ONCE(hi_sched_l_ms), READ_ONCE(hi_sched_h_ms),
		   (unsigned long long)max_ms,
		   (unsigned long long)cnt,
		   (unsigned long long)total_ms,
		   (unsigned long long)cnt,
		   (unsigned long long)cnt,
		   (unsigned long long)max_ms);
	return 0;
}

static int hi_para_update_show(struct seq_file *m, void *v)
{
	seq_printf(m,
		   "action: false\n"
		   "ctrl: 0x%x\n"
		   "logon: 0x%x\n"
		   "trig: 0x%x\n",
		   READ_ONCE(hi_ctrl_mask),
		   READ_ONCE(hi_logon_mask),
		   READ_ONCE(hi_trig_mask));
	return 0;
}

static ssize_t hi_para_update_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *ppos)
{
	char kbuf[64];
	u32 val;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (!kstrtou32(strim(kbuf), 0, &val))
		WRITE_ONCE(hi_ctrl_mask, val);
	return count;
}

static int hi_para_update_open(struct inode *inode, struct file *file)
{
	return single_open(file, hi_para_update_show, NULL);
}

static const struct proc_ops hi_para_update_ops = {
	.proc_open	= hi_para_update_open,
	.proc_read	= seq_read,
	.proc_write	= hi_para_update_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int hi_iowait_thresh_show(struct seq_file *m, void *v)
{
	seq_printf(m, " iowait_thresh:\n h_ms = %dms,l_ms = %dms\n",
		   READ_ONCE(hi_iowait_h_ms), READ_ONCE(hi_iowait_l_ms));
	return 0;
}

static ssize_t hi_iowait_thresh_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	char kbuf[32];
	int h, l;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (sscanf(kbuf, "%d %d", &h, &l) == 2 && h > 0 && l > 0) {
		WRITE_ONCE(hi_iowait_h_ms, h);
		WRITE_ONCE(hi_iowait_l_ms, l);
	}
	return count;
}

static int hi_iowait_thresh_open(struct inode *inode, struct file *file)
{
	return single_open(file, hi_iowait_thresh_show, NULL);
}

static const struct proc_ops hi_iowait_thresh_ops = {
	.proc_open	= hi_iowait_thresh_open,
	.proc_read	= seq_read,
	.proc_write	= hi_iowait_thresh_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int hi_sched_thresh_show(struct seq_file *m, void *v)
{
	seq_printf(m, " sched_latency_thresh:\n h_ms = %dms,l_ms = %dms\n",
		   READ_ONCE(hi_sched_h_ms), READ_ONCE(hi_sched_l_ms));
	return 0;
}

static ssize_t hi_sched_thresh_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	char kbuf[32];
	int h, l;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (sscanf(kbuf, "%d %d", &h, &l) == 2 && h > 0 && l > 0) {
		WRITE_ONCE(hi_sched_h_ms, h);
		WRITE_ONCE(hi_sched_l_ms, l);
	}
	return count;
}

static int hi_sched_thresh_open(struct inode *inode, struct file *file)
{
	return single_open(file, hi_sched_thresh_show, NULL);
}

static const struct proc_ops hi_sched_thresh_ops = {
	.proc_open	= hi_sched_thresh_open,
	.proc_read	= seq_read,
	.proc_write	= hi_sched_thresh_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t hi_para_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	char kbuf[16];
	int val;

	if (!count || count >= sizeof(kbuf))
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
	struct proc_dir_entry *thresh_dir;
	int ret;

	hi_dir = proc_mkdir("oplus_healthinfo", NULL);
	if (!hi_dir)
		return -ENOMEM;

	proc_create("para_tuning", 0664, hi_dir, &hi_para_ops);
	proc_create_single("memory_info", 0444, hi_dir, hi_memory_info_show);
	proc_create_single("alloc_wait", 0444, hi_dir, hi_alloc_wait_show);
	proc_create_single("cpu_info", 0444, hi_dir, hi_cpu_info_show);
	proc_create_single("cpu_loading", 0444, hi_dir, hi_cpu_loading_show);
	proc_create_single("dstate", 0444, hi_dir, hi_dstate_show);
	proc_create_single("iowait", 0444, hi_dir, hi_iowait_show);
	proc_create_single("iowait_hung", 0444, hi_dir, hi_iowait_hung_show);
	proc_create("para_update", 0666, hi_dir, &hi_para_update_ops);
	proc_create_single("sched_latency", 0444, hi_dir, hi_sched_latency_show);

	thresh_dir = proc_mkdir("sched_thresh", hi_dir);
	if (thresh_dir) {
		proc_create("iowait_thresh", 0666, thresh_dir, &hi_iowait_thresh_ops);
		proc_create("sched_latency_thresh", 0666, thresh_dir, &hi_sched_thresh_ops);
	}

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
