// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus task_cpustats (/proc/task_cpustats) for SM6225 / Linux 6.18.
 * Adapted from OnePlusOSS cpu/sched/task_cpustats/task_cpustats.c.
 */
#define pr_fmt(fmt) "oplus_task_cpustats: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/cputime.h>
#include <linux/rcupdate.h>
#include <linux/atomic.h>
#include <linux/string.h>

static atomic_t g_task_cpustats_enable = ATOMIC_INIT(1);

static int task_cpustats_show(struct seq_file *m, void *v)
{
	struct task_struct *p;
	int shown = 0;

	if (!atomic_read(&g_task_cpustats_enable))
		return 0;

	rcu_read_lock();
	for_each_process(p) {
		u64 utime = 0, stime = 0;
		u64 total_ms;

		if (shown >= 64)
			break;
		task_cputime_adjusted(p, &utime, &stime);
		total_ms = (utime + stime) / NSEC_PER_MSEC;
		if (!total_ms)
			continue;
		seq_printf(m, "%d\t%d\t%llu\t%s\n",
			   p->pid,
			   from_kuid_munged(&init_user_ns, task_uid(p)),
			   (unsigned long long)total_ms,
			   p->comm);
		shown++;
	}
	rcu_read_unlock();
	return 0;
}

static int task_cpustats_open(struct inode *inode, struct file *file)
{
	return single_open(file, task_cpustats_show, NULL);
}

static ssize_t task_cpustats_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	char kbuf[16];
	int val;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (!kstrtoint(strim(kbuf), 0, &val))
		atomic_set(&g_task_cpustats_enable, !!val);
	return count;
}

static const struct proc_ops task_cpustats_fops = {
	.proc_open	= task_cpustats_open,
	.proc_read	= seq_read,
	.proc_write	= task_cpustats_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_task_cpustats_init(void)
{
	if (!proc_create("task_cpustats", 0666, NULL, &task_cpustats_fops))
		return -ENOMEM;
	return 0;
}
late_initcall(oplus_task_cpustats_init);

MODULE_DESCRIPTION("Oplus task_cpustats interface for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
