// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus power procs_load interface (/proc/oplus_power/top_process) for Linux 6.18.
 * Adapted from OnePlusOSS power/procs_load/oplus_procs_load.c.
 */
#define pr_fmt(fmt) "oplus_power: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/cputime.h>
#include <linux/rcupdate.h>
#include <linux/sort.h>

#define TOP_PROCS_MAX		16
#define TOP_PROCS_SCAN_MAX	128

struct proc_cpu_entry {
	pid_t pid;
	uid_t uid;
	u64 cpu_ns;
	char comm[TASK_COMM_LEN];
};

static int cmp_proc_cpu_desc(const void *a, const void *b)
{
	const struct proc_cpu_entry *pa = a;
	const struct proc_cpu_entry *pb = b;

	if (pa->cpu_ns < pb->cpu_ns)
		return 1;
	if (pa->cpu_ns > pb->cpu_ns)
		return -1;
	return 0;
}

static int top_process_show(struct seq_file *m, void *v)
{
	struct proc_cpu_entry *arr;
	struct task_struct *p;
	int count = 0, i, show;

	arr = kcalloc(TOP_PROCS_SCAN_MAX, sizeof(*arr), GFP_KERNEL);
	if (!arr)
		return -ENOMEM;

	rcu_read_lock();
	for_each_process(p) {
		u64 utime = 0, stime = 0;

		if (count >= TOP_PROCS_SCAN_MAX)
			break;
		task_cputime_adjusted(p, &utime, &stime);
		if (!(utime + stime))
			continue;
		arr[count].pid = p->pid;
		arr[count].uid = from_kuid_munged(&init_user_ns, task_uid(p));
		arr[count].cpu_ns = utime + stime;
		get_task_comm(arr[count].comm, p);
		count++;
	}
	rcu_read_unlock();

	if (count > 1)
		sort(arr, count, sizeof(*arr), cmp_proc_cpu_desc, NULL);

	show = min(count, TOP_PROCS_MAX);
	for (i = 0; i < show; i++)
		seq_printf(m, "%d %u %llu %s\n",
			   arr[i].pid, arr[i].uid,
			   (unsigned long long)(arr[i].cpu_ns / NSEC_PER_MSEC),
			   arr[i].comm);

	kfree(arr);
	return 0;
}

static int top_process_open(struct inode *inode, struct file *file)
{
	return single_open(file, top_process_show, NULL);
}

static const struct proc_ops top_process_fops = {
	.proc_open	= top_process_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_procs_load_init(void)
{
	struct proc_dir_entry *p_parent;

	p_parent = proc_mkdir("oplus_power", NULL);
	if (!p_parent)
		return -ENOMEM;

	proc_create("top_process", 0444, p_parent, &top_process_fops);
	return 0;
}
late_initcall(oplus_procs_load_init);

MODULE_DESCRIPTION("Oplus power top_process interface for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
