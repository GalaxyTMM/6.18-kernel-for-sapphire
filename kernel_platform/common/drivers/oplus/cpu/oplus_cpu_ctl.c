// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus UA CPU ioctl (/proc/oplus_cpu/ua_ctrl) and touch boost info
 * (/proc/oplus_touch_boost/touch_info) for SM6225 / Linux 6.18.
 * Adapted from OnePlusOSS cpu/uad/ua_ioctl/{ua_ioctl_common.c,touch_ioctl.c}.
 */
#define pr_fmt(fmt) "oplus_cpu_ctl: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/ioctl.h>
#include <linux/atomic.h>

enum cpu_ioctrl_cmd {
	SET_UA_STATUS = 1,
	GET_UTIL_INFO,
	CPU_CTRL_CMD_MAX
};

enum ua_status {
	UA_AUDIO_ON = 0,
	UA_AUDIO_OFF,
	UA_AUDIO_UREGNT,
	UA_MAX_STATUS
};

struct ua_info_data {
	int status;
	unsigned long frame_prev_util_scale;
	unsigned long frame_curr_util_scale;
};

#define CPU_CTRL_MAGIC 'o'
#define CPU_CTRL_SET_UA_STATUS \
	_IOWR(CPU_CTRL_MAGIC, SET_UA_STATUS, struct ua_info_data)
#define CPU_CTRL_GET_UTIL_INFO \
	_IOR(CPU_CTRL_MAGIC, GET_UTIL_INFO, struct ua_info_data)

static struct proc_dir_entry *ua_cpu_dir;
static struct proc_dir_entry *touch_boost_dir;
static atomic_t g_ua_status = ATOMIC_INIT(UA_AUDIO_OFF);
static atomic_t g_touch_info = ATOMIC_INIT(0);

static ssize_t ua_ctrl_read(struct file *file, char __user *buf,
			    size_t count, loff_t *ppos)
{
	/* Matches live sapphire behavior (/proc/oplus_cpu/ua_ctrl -> EIO) */
	return -EIO;
}

static long ua_ctrl_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ua_info_data data = {0};
	void __user *uarg = (void __user *)arg;

	if (_IOC_TYPE(cmd) != CPU_CTRL_MAGIC || _IOC_NR(cmd) >= CPU_CTRL_CMD_MAX)
		return -ENOTTY;

	switch (cmd) {
	case CPU_CTRL_SET_UA_STATUS:
		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		if (data.status >= 0 && data.status < UA_MAX_STATUS)
			atomic_set(&g_ua_status, data.status);
		return 0;
	case CPU_CTRL_GET_UTIL_INFO:
		data.status = atomic_read(&g_ua_status);
		if (copy_to_user(uarg, &data, sizeof(data)))
			return -EFAULT;
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct proc_ops ua_ctrl_fops = {
	.proc_read		= ua_ctrl_read,
	.proc_ioctl		= ua_ctrl_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl	= ua_ctrl_ioctl,
#endif
	.proc_lseek		= noop_llseek,
};

static ssize_t touch_info_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	char kbuf[16];
	int len = scnprintf(kbuf, sizeof(kbuf), "%d\n", atomic_read(&g_touch_info));

	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static const struct proc_ops touch_info_fops = {
	.proc_read	= touch_info_read,
	.proc_lseek	= default_llseek,
};

static int __init oplus_cpu_ctl_init(void)
{
	ua_cpu_dir = proc_mkdir("oplus_cpu", NULL);
	if (ua_cpu_dir)
		proc_create("ua_ctrl", 0777, ua_cpu_dir, &ua_ctrl_fops);

	touch_boost_dir = proc_mkdir("oplus_touch_boost", NULL);
	if (touch_boost_dir)
		proc_create("touch_info", 0444, touch_boost_dir, &touch_info_fops);

	return 0;
}
late_initcall(oplus_cpu_ctl_init);

MODULE_DESCRIPTION("Oplus UA CPU ioctl & touch boost info for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
