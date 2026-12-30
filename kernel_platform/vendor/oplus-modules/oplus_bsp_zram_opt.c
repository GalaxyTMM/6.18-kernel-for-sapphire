// SPDX-License-Identifier: GPL-2.0-only
/*
 * Adapted from OnePlus SM8550 zram_opt.c for SM6225 / Linux 6.18 GKI.
 */
#define pr_fmt(fmt) "zram_opt: " fmt

#include <linux/module.h>
#include <linux/types.h>
#include <linux/swap.h>
#include <linux/proc_fs.h>
#include <linux/mm.h>
#include <linux/sched/task.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/sysfs.h>
#include <linux/string.h>
#include <linux/sizes.h>
#include <trace/hooks/vmscan.h>
#include <trace/hooks/mm.h>
#include <trace/hooks/signal.h>
#include <trace/events/vmscan.h>
#include "sa_common.h"

#define PARA_BUF_LEN	256
#define REAPER_SZ	(SZ_1M * 32 / PAGE_SIZE)

static int g_direct_swappiness = 20;
static int g_swappiness = 100;
static int g_hybridswapd_swappiness = 120;
static unsigned long g_balance_thresh_pages;
static atomic_long_t g_allocstall_ux = ATOMIC_LONG_INIT(0);
static struct proc_dir_entry *para_entry;

static void zo_set_swappiness(void *data, int *swappiness)
{
	if (current_is_kswapd())
		*swappiness = READ_ONCE(g_swappiness);
	else
		*swappiness = READ_ONCE(g_direct_swappiness);
}

static void balance_reclaim(void *unused, bool *balance_anon_file_reclaim)
{
	unsigned long free_pages = global_zone_page_state(NR_FREE_PAGES);

	*balance_anon_file_reclaim = (free_pages >= READ_ONCE(g_balance_thresh_pages));
}

static void zo_killed_process_handler(void *unused, struct task_struct *killer,
				      struct task_struct *killee, bool *reap)
{
	unsigned long pages = 0;
	char c;

	if (unlikely(!killer || !killee))
		return;

	c = killer->comm[0];
	if (likely(c != 'l' && c != 'a' && c != 'P'))
		return;

	if (!strcmp(killer->comm, "lmkd") ||
	    !strcmp(killer->comm, "athena_killer") ||
	    !strcmp(killer->comm, "PreKillActionT")) {
		task_lock(killee);
		if (killee->mm)
			pages = get_mm_counter(killee->mm, MM_ANONPAGES) +
				get_mm_counter(killee->mm, MM_SWAPENTS);
		task_unlock(killee);

		if (pages > REAPER_SZ)
			*reap = true;
	}
}

static void count_ux_allocstall(void *data, int order, gfp_t gfp_flags)
{
	if (test_task_ux(current))
		atomic_long_inc(&g_allocstall_ux);
}

static int debug_get_val(char *buf, char *token, unsigned long *val)
{
	int ret;
	char *str = strstr(buf, token);

	if (!str)
		return -EINVAL;

	ret = kstrtoul(str + strlen(token), 0, val);
	if (ret || *val > 200)
		return -EINVAL;

	return 0;
}

static ssize_t swappiness_para_write(struct file *file,
				     const char __user *buff,
				     size_t len, loff_t *ppos)
{
	char kbuf[PARA_BUF_LEN] = {0};
	char *str;
	unsigned long val;

	if (len == 0 || len > PARA_BUF_LEN - 1) {
		pr_err("len %zu is invalid\n", len);
		return -EINVAL;
	}
	if (copy_from_user(kbuf, buff, len))
		return -EFAULT;
	kbuf[len] = '\0';

	str = strstrip(kbuf);
	if (!debug_get_val(str, "vm_swappiness=", &val)) {
		g_swappiness = val;
		return len;
	}
	if (!debug_get_val(str, "direct_swappiness=", &val)) {
		g_direct_swappiness = val;
		return len;
	}
	if (!debug_get_val(str, "swapd_swappiness=", &val)) {
		g_hybridswapd_swappiness = val;
		return len;
	}
	return -EINVAL;
}

static ssize_t swappiness_para_read(struct file *file, char __user *buffer,
				    size_t count, loff_t *off)
{
	char kbuf[PARA_BUF_LEN];
	int len;

	len = scnprintf(kbuf, sizeof(kbuf),
			"vm_swappiness: %d\n"
			"direct_swappiness: %d\n"
			"swapd_swappiness: %d\n"
			"balance_anon_file_reclaim: true\n",
			g_swappiness, g_direct_swappiness,
			g_hybridswapd_swappiness);
	return simple_read_from_buffer(buffer, count, off, kbuf, len);
}

static const struct proc_ops proc_swappiness_para_ops = {
	.proc_write	= swappiness_para_write,
	.proc_read	= swappiness_para_read,
	.proc_lseek	= default_llseek,
};

static int __init zram_opt_init(void)
{
	struct sysinfo si;
	int ret;

	si_meminfo(&si);
	g_balance_thresh_pages = max_t(unsigned long, si.totalram / 12, 1UL);

	para_entry = proc_create("oplus_mem/swappiness_para", 0666, NULL,
				 &proc_swappiness_para_ops);
	if (!para_entry) {
		struct proc_dir_entry *root = proc_mkdir("oplus_mem", NULL);

		para_entry = proc_create("swappiness_para", 0666, root,
					 &proc_swappiness_para_ops);
	}

	ret = register_trace_android_vh_tune_swappiness(zo_set_swappiness, NULL);
	if (ret)
		pr_warn("tune_swappiness hook failed: %d\n", ret);

	ret = register_trace_android_rvh_set_balance_anon_file_reclaim(balance_reclaim, NULL);
	if (ret)
		pr_warn("balance_anon_file_reclaim hook failed: %d\n", ret);

	ret = register_trace_android_vh_killed_process(zo_killed_process_handler, NULL);
	if (ret)
		pr_warn("killed_process hook failed: %d\n", ret);

	ret = register_trace_mm_vmscan_direct_reclaim_begin(count_ux_allocstall, NULL);
	if (ret)
		pr_warn("direct_reclaim_begin hook failed: %d\n", ret);

	return 0;
}

/* android_rvh_set_balance_anon_file_reclaim is a restricted hook (permanent). */
module_init(zram_opt_init);

static int param_get_allocstall_ux(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%ld\n", atomic_long_read(&g_allocstall_ux));
}

static const struct kernel_param_ops allocstall_ux_ops = {
	.get = param_get_allocstall_ux,
};

module_param_named(vm_swappiness, g_swappiness, int, 0644);
module_param_named(direct_vm_swappiness, g_direct_swappiness, int, 0644);
module_param_named(hybridswapd_swappiness, g_hybridswapd_swappiness, int, 0644);
module_param_cb(allocstall_ux, &allocstall_ux_ops, NULL, 0444);
MODULE_DESCRIPTION("Oplus zram_opt adapted for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
