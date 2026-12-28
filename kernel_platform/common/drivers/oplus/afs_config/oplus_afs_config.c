// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus AFS config interface (/proc/oplus_afs_config) for SM6225 / Linux 6.18.
 * Matches live sapphire layout: afs_config (rw), afs_enable (rw, default 1).
 */
#define pr_fmt(fmt) "oplus_afs_config: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/string.h>

#define AFS_CONFIG_MAX_LEN	4096

static struct proc_dir_entry *afs_dir;
static DEFINE_MUTEX(afs_lock);
static int g_afs_enable = 1;
static char g_afs_config[AFS_CONFIG_MAX_LEN];
static size_t g_afs_config_len;

static ssize_t afs_enable_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	char kbuf[16];
	int len;

	len = scnprintf(kbuf, sizeof(kbuf), "%d\n", READ_ONCE(g_afs_enable));
	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static ssize_t afs_enable_write(struct file *file, const char __user *buf,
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
	WRITE_ONCE(g_afs_enable, !!val);
	return count;
}

static const struct proc_ops afs_enable_fops = {
	.proc_read	= afs_enable_read,
	.proc_write	= afs_enable_write,
	.proc_lseek	= default_llseek,
};

static ssize_t afs_config_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	ssize_t ret;

	mutex_lock(&afs_lock);
	ret = simple_read_from_buffer(buf, count, ppos,
				      g_afs_config, g_afs_config_len);
	mutex_unlock(&afs_lock);
	return ret;
}

static ssize_t afs_config_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	size_t len = min(count, sizeof(g_afs_config) - 1);

	mutex_lock(&afs_lock);
	if (copy_from_user(g_afs_config, buf, len)) {
		mutex_unlock(&afs_lock);
		return -EFAULT;
	}
	g_afs_config[len] = '\0';
	g_afs_config_len = len;
	mutex_unlock(&afs_lock);
	return count;
}

static const struct proc_ops afs_config_fops = {
	.proc_read	= afs_config_read,
	.proc_write	= afs_config_write,
	.proc_lseek	= default_llseek,
};

static int __init oplus_afs_config_init(void)
{
	afs_dir = proc_mkdir("oplus_afs_config", NULL);
	if (!afs_dir)
		return -ENOMEM;

	if (!proc_create("afs_config", 0666, afs_dir, &afs_config_fops))
		pr_warn("failed to create afs_config\n");
	if (!proc_create("afs_enable", 0666, afs_dir, &afs_enable_fops))
		pr_warn("failed to create afs_enable\n");
	return 0;
}
late_initcall(oplus_afs_config_init);

MODULE_DESCRIPTION("Oplus AFS config interface for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
