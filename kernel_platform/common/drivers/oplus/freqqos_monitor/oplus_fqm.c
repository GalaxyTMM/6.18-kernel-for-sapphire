// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus freqqos monitor (/proc/oplus_freqreq_monitor) for SM6225 / Linux 6.18.
 * Adapted from OnePlusOSS cpu/freqqos_monitor/fqm_sysfs.c; strlcpy -> strscpy.
 */
#define pr_fmt(fmt) "oplus_fqm: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/string.h>

#define FREQQOS_MONITOR_NODE	"oplus_freqreq_monitor"
#define FQM_MAX_CLUSTERS	2 /* SM6225: 4xA53 + 4xA73 */
#define FQM_DEFAULT_THRESHOLD	4000000

static struct proc_dir_entry *fqm_dir;
static int g_fqm_monitor_enable = 1;
static int g_fqm_debug_enable;
static int g_fqm_threshold[FQM_MAX_CLUSTERS] = {
	FQM_DEFAULT_THRESHOLD, FQM_DEFAULT_THRESHOLD
};

static ssize_t proc_fqm_debug_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *ppos)
{
	char buffer[16];
	int val;

	if (!count || count >= sizeof(buffer))
		return -EINVAL;
	if (copy_from_user(buffer, buf, count))
		return -EFAULT;
	buffer[count] = '\0';
	if (kstrtoint(strstrip(buffer), 10, &val))
		return -EINVAL;
	WRITE_ONCE(g_fqm_debug_enable, !!val);
	return count;
}

static ssize_t proc_fqm_debug_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	char buffer[24];
	int len = scnprintf(buffer, sizeof(buffer), "enabled=%d\n",
			    READ_ONCE(g_fqm_debug_enable));

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static const struct proc_ops fqm_debug_fops = {
	.proc_write	= proc_fqm_debug_write,
	.proc_read	= proc_fqm_debug_read,
	.proc_lseek	= default_llseek,
};

static ssize_t proc_fqm_enable_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	char buffer[16];
	int val;

	if (!count || count >= sizeof(buffer))
		return -EINVAL;
	if (copy_from_user(buffer, buf, count))
		return -EFAULT;
	buffer[count] = '\0';
	if (kstrtoint(strstrip(buffer), 10, &val))
		return -EINVAL;
	WRITE_ONCE(g_fqm_monitor_enable, !!val);
	return count;
}

static ssize_t proc_fqm_enable_read(struct file *file, char __user *buf,
				    size_t count, loff_t *ppos)
{
	char buffer[24];
	int len = scnprintf(buffer, sizeof(buffer), "enabled=%d\n",
			    READ_ONCE(g_fqm_monitor_enable));

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static const struct proc_ops fqm_enable_fops = {
	.proc_write	= proc_fqm_enable_write,
	.proc_read	= proc_fqm_enable_read,
	.proc_lseek	= default_llseek,
};

static ssize_t proc_fqm_threshold_write(struct file *file, const char __user *buf,
					size_t count, loff_t *ppos)
{
	char buffer[128];
	char *temp_str, *token;
	char str_val[16];
	int i = 0, threshold;

	if (!count)
		return -EINVAL;
	if (count > sizeof(buffer) - 1)
		count = sizeof(buffer) - 1;
	if (copy_from_user(buffer, buf, count))
		return -EFAULT;
	buffer[count] = '\0';
	temp_str = strstrip(buffer);
	while ((token = strsep(&temp_str, " ")) && i < FQM_MAX_CLUSTERS) {
		if (!*token)
			continue;
		strscpy(str_val, token, sizeof(str_val));
		if (!kstrtoint(strstrip(str_val), 10, &threshold) &&
		    threshold > 0 && threshold <= FQM_DEFAULT_THRESHOLD)
			WRITE_ONCE(g_fqm_threshold[i], threshold);
		i++;
	}
	return count;
}

static ssize_t proc_fqm_threshold_read(struct file *file, char __user *buf,
				       size_t count, loff_t *ppos)
{
	char buffer[128];
	int i, len = 0;

	for (i = 0; i < FQM_MAX_CLUSTERS; i++)
		len += scnprintf(buffer + len, sizeof(buffer) - len, "%d ",
				 READ_ONCE(g_fqm_threshold[i]));
	len += scnprintf(buffer + len, sizeof(buffer) - len, "\n");
	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static const struct proc_ops fqm_threshold_fops = {
	.proc_write	= proc_fqm_threshold_write,
	.proc_read	= proc_fqm_threshold_read,
	.proc_lseek	= default_llseek,
};

static int __init oplus_fqm_init(void)
{
	fqm_dir = proc_mkdir(FREQQOS_MONITOR_NODE, NULL);
	if (!fqm_dir)
		return -ENOMEM;

	proc_create("fqm_debug", 0666, fqm_dir, &fqm_debug_fops);
	proc_create("fqm_enable", 0666, fqm_dir, &fqm_enable_fops);
	proc_create("freq_threshold", 0666, fqm_dir, &fqm_threshold_fops);
	return 0;
}
late_initcall(oplus_fqm_init);

MODULE_DESCRIPTION("Oplus freqreq monitor proc interface for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
