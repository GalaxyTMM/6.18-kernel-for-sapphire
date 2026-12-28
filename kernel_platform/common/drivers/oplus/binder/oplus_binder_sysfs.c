// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus binder strategy proc interface (/proc/oplus_binder) for SM6225 / Linux 6.18.
 * Adapted from OnePlusOSS ipc/binder_sysfs.c; matches live sapphire defaults
 * and output formats without altering core drivers/android/binder.c ABI.
 */
#define pr_fmt(fmt) "oplus_binder: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/string.h>

#define OPLUS_BINDER_PROC_DIR	"oplus_binder"

static struct proc_dir_entry *d_oplus_binder;

/* Defaults matching live sapphire recon */
int g_async_ux_enable = 1;
EXPORT_SYMBOL_GPL(g_async_ux_enable);
int g_set_last_async_ux = 1;
EXPORT_SYMBOL_GPL(g_set_last_async_ux);
int g_set_async_ux_after_pending = 1;
EXPORT_SYMBOL_GPL(g_set_async_ux_after_pending);
int g_unset_async_ux_inrestore = 1;
EXPORT_SYMBOL_GPL(g_unset_async_ux_inrestore);
int g_use_t_vendordata;
EXPORT_SYMBOL_GPL(g_use_t_vendordata);
int g_binder_sched_debug;
EXPORT_SYMBOL_GPL(g_binder_sched_debug);

#define BINDER_INT_PROC(_name, _var) \
static ssize_t proc_##_name##_read(struct file *file, char __user *buf, \
				   size_t count, loff_t *ppos) \
{ \
	char kbuf[24]; \
	int len = scnprintf(kbuf, sizeof(kbuf), "%d\n", READ_ONCE(_var)); \
	return simple_read_from_buffer(buf, count, ppos, kbuf, len); \
} \
static ssize_t proc_##_name##_write(struct file *file, const char __user *buf, \
				    size_t count, loff_t *ppos) \
{ \
	char kbuf[16]; \
	int val; \
	if (!count || count >= sizeof(kbuf)) \
		return -EINVAL; \
	if (copy_from_user(kbuf, buf, count)) \
		return -EFAULT; \
	kbuf[count] = '\0'; \
	if (kstrtoint(strim(kbuf), 10, &val)) \
		return -EINVAL; \
	WRITE_ONCE(_var, val); \
	return count; \
} \
static const struct proc_ops proc_##_name##_fops = { \
	.proc_read	= proc_##_name##_read, \
	.proc_write	= proc_##_name##_write, \
	.proc_lseek	= default_llseek, \
}

BINDER_INT_PROC(async_ux_enable, g_async_ux_enable);
BINDER_INT_PROC(set_last_async_ux, g_set_last_async_ux);
BINDER_INT_PROC(set_async_ux_after_pending, g_set_async_ux_after_pending);
BINDER_INT_PROC(unset_async_ux_inrestore, g_unset_async_ux_inrestore);
BINDER_INT_PROC(use_t_vendordata, g_use_t_vendordata);
BINDER_INT_PROC(sched_debug, g_binder_sched_debug);

static ssize_t proc_ux_flag_read(struct file *file, char __user *buf,
				 size_t count, loff_t *ppos)
{
	char kbuf[128];
	int len;

	len = scnprintf(kbuf, sizeof(kbuf), "comm=%s pid=%d tgid=%d enable=%d\n",
			current->comm, current->pid, current->tgid, 0);
	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static ssize_t proc_ux_flag_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	char kbuf[64];
	size_t len = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	/* Accepted safely; full per-task flag lives in oplus_bsp_sched_assist */
	return count;
}

static const struct proc_ops proc_ux_flag_fops = {
	.proc_read	= proc_ux_flag_read,
	.proc_write	= proc_ux_flag_write,
	.proc_lseek	= default_llseek,
};

static ssize_t proc_all_tasks_ux_sts_read(struct file *file, char __user *buf,
					   size_t count, loff_t *ppos)
{
	static const char msg[] = "pls check dmesg [async_ux_tasks]\n";

	return simple_read_from_buffer(buf, count, ppos, msg, sizeof(msg) - 1);
}

static const struct proc_ops proc_all_tasks_ux_sts_fops = {
	.proc_read	= proc_all_tasks_ux_sts_read,
	.proc_lseek	= default_llseek,
};

static int __init oplus_binder_sysfs_init(void)
{
	d_oplus_binder = proc_mkdir(OPLUS_BINDER_PROC_DIR, NULL);
	if (!d_oplus_binder)
		return -ENOMEM;

	proc_create("all_tasks_ux_sts", 0444, d_oplus_binder,
		    &proc_all_tasks_ux_sts_fops);
	proc_create("async_ux_enable", 0666, d_oplus_binder,
		    &proc_async_ux_enable_fops);
	proc_create("sched_debug", 0666, d_oplus_binder,
		    &proc_sched_debug_fops);
	proc_create("set_async_ux_after_pending", 0666, d_oplus_binder,
		    &proc_set_async_ux_after_pending_fops);
	proc_create("set_last_async_ux", 0666, d_oplus_binder,
		    &proc_set_last_async_ux_fops);
	proc_create("unset_async_ux_inrestore", 0666, d_oplus_binder,
		    &proc_unset_async_ux_inrestore_fops);
	proc_create("use_t_vendordata", 0666, d_oplus_binder,
		    &proc_use_t_vendordata_fops);
	proc_create("ux_flag", 0666, d_oplus_binder,
		    &proc_ux_flag_fops);
	return 0;
}
late_initcall(oplus_binder_sysfs_init);

MODULE_DESCRIPTION("Oplus binder strategy proc interface for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
