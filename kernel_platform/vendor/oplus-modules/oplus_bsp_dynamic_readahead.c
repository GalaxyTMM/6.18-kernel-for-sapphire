// SPDX-License-Identifier: GPL-2.0-only
/*
 * Adapted from OnePlus SM8550 dynamic_readahead.c for SM6225 / Linux 6.18 GKI.
 */
#define pr_fmt(fmt) "dynamic_readahead: " fmt

#include <linux/module.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/vmstat.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/cred.h>
#include <linux/sched/rt.h>
#include <trace/hooks/mm.h>
#include "sa_common.h"

static unsigned long long high_wm;
static bool enable = true;
module_param(enable, bool, 0644);

static bool is_key_task(struct task_struct *tsk)
{
	return test_task_ux(tsk) || is_fg(task_uid(tsk).val) || rt_task(tsk);
}

static inline bool is_lowmem(void)
{
	return global_zone_page_state(NR_FREE_PAGES) < high_wm;
}

static void adjust_readaround(void *data, unsigned int ra_pages, pgoff_t offset,
			      pgoff_t *start, unsigned int *size,
			      unsigned int *async_size)
{
	if (is_key_task(current))
		return;

	if (is_lowmem()) {
		ra_pages /= 2;
		*start = max_t(long, 0, (long)offset - (long)(ra_pages / 2));
		*size = ra_pages;
		*async_size = ra_pages / 4;
	}
}

/* UFS SM6225 caps for non-key background tasks to prevent queue flooding. */
#define RA_BG_MAX_PAGES		64UL /* 256 KiB */
#define RA_LOWMEM_MAX_PAGES	32UL /* 128 KiB */

static void adjust_readahead(void *data, struct readahead_control *ractl,
			     unsigned long *max_pages)
{
	struct file_ra_state *ra;
	unsigned long cap;

	if (!ractl || !ractl->file)
		return;
	if (is_key_task(current))
		return;

	ra = &ractl->file->f_ra;
	if (is_lowmem()) {
		cap = clamp_t(unsigned long, ra->ra_pages / 2, 1UL, RA_LOWMEM_MAX_PAGES);
		*max_pages = min(*max_pages, cap);
	} else {
		*max_pages = min(*max_pages, RA_BG_MAX_PAGES);
	}
}

static int __init dynamic_readahead_init(void)
{
	struct sysinfo si;
	int ret;

	if (!enable)
		return 0;

	si_meminfo(&si);
	high_wm = max_t(unsigned long long, si.totalram / 16, 1ULL);

	ret = register_trace_android_vh_tune_mmap_readaround(adjust_readaround, NULL);
	if (ret) {
		pr_err("tune_mmap_readaround failed: %d\n", ret);
		return ret;
	}

	ret = register_trace_android_vh_ra_tuning_max_page(adjust_readahead, NULL);
	if (ret) {
		unregister_trace_android_vh_tune_mmap_readaround(adjust_readaround, NULL);
		pr_err("ra_tuning_max_page failed: %d\n", ret);
		return ret;
	}

	pr_info("init done (high_wm=%llu pages)\n", high_wm);
	return 0;
}

static void __exit dynamic_readahead_exit(void)
{
	unregister_trace_android_vh_ra_tuning_max_page(adjust_readahead, NULL);
	unregister_trace_android_vh_tune_mmap_readaround(adjust_readaround, NULL);
}

module_init(dynamic_readahead_init);
module_exit(dynamic_readahead_exit);

MODULE_DESCRIPTION("Oplus dynamic_readahead adapted for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
