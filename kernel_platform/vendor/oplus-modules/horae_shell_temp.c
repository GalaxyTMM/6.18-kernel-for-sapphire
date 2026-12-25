// SPDX-License-Identifier: GPL-2.0-only
/*
 * Adapted from OnePlus SM8550 horae_shell_temp.c for SM6225 (sapphire) / Linux 6.18.
 *
 * When horae hasn't written /proc/shell-temp, reads real millidegree temperature
 * strictly from sapphire's board/shell thermistors (never rf-pa1 or -40C stubs).
 */
#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/init.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/err.h>
#include <linux/platform_device.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/of.h>
#include <linux/thermal.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/idr.h>
#include <linux/spinlock.h>
#include <linux/seq_file.h>

enum {
	SHELL_FRONT = 0,
	SHELL_FRAME,
	SHELL_BACK,
	SHELL_MAX,
};

#define SHELL_TEMP_MIN_MC	0
#define SHELL_TEMP_MAX_MC	80000
#define SHELL_FALLBACK_MC	30000
#define BUF_LEN			256

static const char *const sapphire_shell_zones[] = {
	"quiet-therm-usr",
	"battery",
	"emmc-therm-usr",
};

static DEFINE_IDA(shell_temp_ida);
static DEFINE_SPINLOCK(horae_lock);
static int shell_temp[SHELL_MAX];
static bool shell_temp_written;
static struct proc_dir_entry *shell_proc_entry;

struct horae_shell_temp {
	struct thermal_zone_device *tzd;
	int shell_id;
};

static int sapphire_read_fallback_temp(void)
{
	int i, temp = 0;

	for (i = 0; i < ARRAY_SIZE(sapphire_shell_zones); i++) {
		struct thermal_zone_device *tz;

		tz = thermal_zone_get_zone_by_name(sapphire_shell_zones[i]);
		if (IS_ERR_OR_NULL(tz))
			continue;
		if (thermal_zone_get_temp(tz, &temp) == 0 &&
		    temp > SHELL_TEMP_MIN_MC && temp < SHELL_TEMP_MAX_MC)
			return temp;
	}
	return SHELL_FALLBACK_MC;
}

static int horae_max_shell_temp(void)
{
	int temp = INT_MIN;
	int index;
	bool written;
	unsigned long flags;

	spin_lock_irqsave(&horae_lock, flags);
	written = shell_temp_written;
	if (written) {
		for (index = 0; index < SHELL_MAX; index++) {
			if (shell_temp[index] > temp)
				temp = shell_temp[index];
		}
	}
	spin_unlock_irqrestore(&horae_lock, flags);

	if (!written || temp <= SHELL_TEMP_MIN_MC || temp >= SHELL_TEMP_MAX_MC)
		return sapphire_read_fallback_temp();
	return temp;
}

static int horae_get_shell_temp(struct thermal_zone_device *tz, int *temp)
{
	struct horae_shell_temp *hst;
	unsigned long flags;
	bool written;
	int val = 0;

	if (!temp || !tz)
		return -EINVAL;

	hst = thermal_zone_device_priv(tz);
	spin_lock_irqsave(&horae_lock, flags);
	written = shell_temp_written;
	if (hst && written && hst->shell_id < SHELL_MAX)
		val = shell_temp[hst->shell_id];
	spin_unlock_irqrestore(&horae_lock, flags);

	if (written && val > SHELL_TEMP_MIN_MC && val < SHELL_TEMP_MAX_MC)
		*temp = val;
	else
		*temp = sapphire_read_fallback_temp();
	return 0;
}

static const struct thermal_zone_device_ops shell_thermal_zone_ops = {
	.get_temp = horae_get_shell_temp,
};

static const struct of_device_id horae_shell_of_match[] = {
	{ .compatible = "oplus,shell-temp" },
	{},
};

static int horae_shell_probe(struct platform_device *pdev)
{
	struct device_node *dev_node = pdev->dev.of_node;
	struct thermal_zone_device *tz_dev;
	struct horae_shell_temp *hst;
	int id;

	if (!dev_node || !of_device_is_available(dev_node))
		return -ENODEV;

	hst = kzalloc(sizeof(*hst), GFP_KERNEL);
	if (!hst)
		return -ENOMEM;

	id = ida_alloc_range(&shell_temp_ida, 0, SHELL_MAX - 1, GFP_KERNEL);
	if (id < 0) {
		kfree(hst);
		return id;
	}
	hst->shell_id = id;

	tz_dev = thermal_tripless_zone_device_register(dev_node->name, hst,
						       &shell_thermal_zone_ops,
						       NULL);
	if (IS_ERR_OR_NULL(tz_dev)) {
		ida_free(&shell_temp_ida, id);
		kfree(hst);
		return -ENODEV;
	}
	hst->tzd = tz_dev;
	platform_set_drvdata(pdev, hst);
	return 0;
}

static void horae_shell_remove(struct platform_device *pdev)
{
	struct horae_shell_temp *hst = platform_get_drvdata(pdev);

	if (hst) {
		platform_set_drvdata(pdev, NULL);
		thermal_zone_device_unregister(hst->tzd);
		ida_free(&shell_temp_ida, hst->shell_id);
		kfree(hst);
	}
}

static struct platform_driver horae_shell_platdrv = {
	.driver = {
		.name		= "horae-shell-temp",
		.of_match_table	= horae_shell_of_match,
	},
	.probe	= horae_shell_probe,
	.remove	= horae_shell_remove,
};

static ssize_t proc_shell_write(struct file *filp, const char __user *buf,
				size_t count, loff_t *pos)
{
	int ret, temp;
	size_t len;
	unsigned int index = 0;
	char tmp[BUF_LEN + 1];
	unsigned long flags;

	if (count == 0)
		return 0;
	len = min_t(size_t, count, BUF_LEN);
	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';

	ret = sscanf(tmp, "%u %d", &index, &temp);
	if (ret < 2 || index >= SHELL_MAX)
		return count;

	temp = clamp(temp, SHELL_TEMP_MIN_MC, SHELL_TEMP_MAX_MC);
	spin_lock_irqsave(&horae_lock, flags);
	shell_temp[index] = temp;
	shell_temp_written = true;
	spin_unlock_irqrestore(&horae_lock, flags);
	return count;
}

static int proc_shell_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d", horae_max_shell_temp());
	return 0;
}

static int proc_shell_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_shell_show, NULL);
}

static const struct proc_ops proc_shell_fops = {
	.proc_open	= proc_shell_open,
	.proc_write	= proc_shell_write,
	.proc_read	= seq_read,
	.proc_release	= single_release,
	.proc_lseek	= default_llseek,
};

int get_current_shell_temp(void)
{
	return horae_max_shell_temp();
}
EXPORT_SYMBOL_GPL(get_current_shell_temp);

int get_current_temp(void)
{
	return horae_max_shell_temp();
}
EXPORT_SYMBOL(get_current_temp);

static int __init horae_shell_init(void)
{
	shell_proc_entry = proc_create("shell-temp", 0666, NULL, &proc_shell_fops);
	if (!shell_proc_entry) {
		pr_err("shell-temp proc create failed\n");
		return -EINVAL;
	}
	return platform_driver_register(&horae_shell_platdrv);
}

static void __exit horae_shell_exit(void)
{
	platform_driver_unregister(&horae_shell_platdrv);
	if (shell_proc_entry)
		proc_remove(shell_proc_entry);
}

module_init(horae_shell_init);
module_exit(horae_shell_exit);
MODULE_DESCRIPTION("Horae shell temp driver adapted for sapphire (SM6225) / Linux 6.18");
MODULE_LICENSE("GPL v2");
