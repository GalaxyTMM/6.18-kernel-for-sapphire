// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in Oplus foreground UID tracker (/proc/fg_info/fg_uids) for Linux 6.18.
 */
#define pr_fmt(fmt) "oplus_fg_uid: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sched.h>
#include <linux/cred.h>

#define MAX_FG_UIDS 16

static uid_t fg_uid_list[MAX_FG_UIDS];
static unsigned int fg_uid_cnt;
static DEFINE_SPINLOCK(fg_uid_lock);
static struct proc_dir_entry *fg_dir;

bool oplus_is_fg_uid(uid_t uid)
{
	unsigned int i, cnt;
	unsigned long flags;
	bool found = false;

	spin_lock_irqsave(&fg_uid_lock, flags);
	cnt = fg_uid_cnt;
	for (i = 0; i < cnt; i++) {
		if (fg_uid_list[i] == uid) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&fg_uid_lock, flags);
	return found;
}
EXPORT_SYMBOL_GPL(oplus_is_fg_uid);

static ssize_t fg_uids_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	char kbuf[256];
	char *p, *tok;
	unsigned int cnt = 0;
	uid_t tmp[MAX_FG_UIDS];
	unsigned long flags;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	p = kbuf;
	while ((tok = strsep(&p, " ,\t\n")) != NULL && cnt < MAX_FG_UIDS) {
		unsigned int val;

		if (!*tok)
			continue;
		if (!kstrtouint(tok, 10, &val) && val > 0)
			tmp[cnt++] = (uid_t)val;
	}

	spin_lock_irqsave(&fg_uid_lock, flags);
	fg_uid_cnt = cnt;
	if (cnt)
		memcpy(fg_uid_list, tmp, cnt * sizeof(uid_t));
	spin_unlock_irqrestore(&fg_uid_lock, flags);
	return count;
}

static int fg_uids_show(struct seq_file *m, void *v)
{
	unsigned int i;
	unsigned long flags;

	spin_lock_irqsave(&fg_uid_lock, flags);
	for (i = 0; i < fg_uid_cnt; i++)
		seq_printf(m, "%u%s", fg_uid_list[i],
			   (i + 1 < fg_uid_cnt) ? " " : "");
	spin_unlock_irqrestore(&fg_uid_lock, flags);
	seq_puts(m, "\n");
	return 0;
}

static int fg_uids_open(struct inode *inode, struct file *file)
{
	return single_open(file, fg_uids_show, NULL);
}

static const struct proc_ops fg_uids_ops = {
	.proc_open	= fg_uids_open,
	.proc_read	= seq_read,
	.proc_write	= fg_uids_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_fg_uid_init(void)
{
	fg_dir = proc_mkdir("fg_info", NULL);
	if (!fg_dir)
		return -ENOMEM;
	proc_create("fg_uids", 0664, fg_dir, &fg_uids_ops);
	return 0;
}
late_initcall(oplus_fg_uid_init);

MODULE_DESCRIPTION("Oplus fg_uid built-in for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
