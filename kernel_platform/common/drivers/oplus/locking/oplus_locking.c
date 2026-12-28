// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus locking strategy proc interface (/proc/oplus_locking/thread_info_ctrl)
 * Adapted from OnePlusOSS synchronize/sysfs.c for SM6225 / Linux 6.18.
 */
#define pr_fmt(fmt) "oplus_locking: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/string.h>

#define OPLUS_LOCKING_PROC_DIR	"oplus_locking"

int thread_info_ctrl;
EXPORT_SYMBOL_GPL(thread_info_ctrl);

struct proc_dir_entry *d_oplus_locking;
EXPORT_SYMBOL_GPL(d_oplus_locking);

static ssize_t thread_ctrl_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	char kbuf[8] = {0};
	int onoff;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtoint(strstrip(kbuf), 0, &onoff))
		return -EINVAL;

	WRITE_ONCE(thread_info_ctrl, !!onoff);
	return count;
}

static int thread_ctrl_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(thread_info_ctrl));
	return 0;
}

static int thread_ctrl_open(struct inode *inode, struct file *file)
{
	return single_open(file, thread_ctrl_show, inode);
}

static const struct proc_ops thread_ctrl_ops = {
	.proc_open	= thread_ctrl_open,
	.proc_write	= thread_ctrl_write,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_locking_init(void)
{
	d_oplus_locking = proc_mkdir(OPLUS_LOCKING_PROC_DIR, NULL);
	if (!d_oplus_locking)
		return -ENOMEM;

	proc_create("thread_info_ctrl", 0666, d_oplus_locking, &thread_ctrl_ops);
	return 0;
}
late_initcall(oplus_locking_init);

MODULE_DESCRIPTION("Oplus locking strategy proc interface for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
