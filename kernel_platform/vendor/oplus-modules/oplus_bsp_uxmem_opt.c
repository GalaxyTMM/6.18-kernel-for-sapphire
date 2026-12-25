// SPDX-License-Identifier: GPL-2.0-only
/*
 * Adapted from OnePlus SM8550 uxmem_opt.c for SM6225 (4+4) / Linux 6.18 GKI.
 * Tuned conservatively for 5.5 GiB RAM (32M order-0 + 4M order-1 pool).
 */
#define pr_fmt(fmt) "uxmem_opt: " fmt

#include <linux/module.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/page_ref.h>
#include <linux/highmem.h>
#include <linux/vmstat.h>
#include <linux/proc_fs.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/cpufreq.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/sched/rt.h>
#include <linux/string.h>
#include <linux/sizes.h>
#include <trace/hooks/mm.h>
#include "sa_common.h"
#include "oplus_bsp_uxmem_opt.h"

#define UX_PAGE_POOL_NAME		"ux_page_pool_fillthread"
#define MAX_UXMEM_POOL_ALLOC_RETRIES	5
#define PARA_BUF_LEN			512
#define KMALLOC_MAX_PAGES		8
#define UXMEM_POOL_MAX_PAGES		2

static const unsigned int orders[] = { 0, 1 };
static const unsigned int page_pool_nr_pages[] = {
	(SZ_32M >> PAGE_SHIFT),
	(SZ_4M >> PAGE_SHIFT),
};
#define NUM_ORDERS ARRAY_SIZE(orders)

static struct ux_page_pool *pools[NUM_ORDERS];
static struct task_struct *ux_page_pool_tsk;
static wait_queue_head_t kworkthread_waitq;
static unsigned int kworkthread_wait_flag;
static bool ux_page_pool_enabled;
static bool fillthread_enabled;
static unsigned long ux_pool_alloc_fail;
static unsigned long ux_low_wm_pages;
static struct proc_dir_entry *ux_page_pool_entry;

static bool enable = true;
module_param(enable, bool, 0644);

static int order_to_index(unsigned int order)
{
	int i;

	for (i = 0; i < NUM_ORDERS; i++) {
		if (order == orders[i])
			return i;
	}
	return -1;
}

static void page_pool_wakeup_process(void)
{
	if (unlikely(!ux_page_pool_enabled) || !fillthread_enabled)
		return;
	kworkthread_wait_flag = 1;
	wake_up_interruptible(&kworkthread_waitq);
}

static void page_pool_add(struct ux_page_pool *pool, struct page *page, int mt)
{
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	list_add_tail(&page->lru, &pool->items[mt]);
	pool->count[mt]++;
	spin_unlock_irqrestore(&pool->lock, flags);
}

static struct page *page_pool_remove(struct ux_page_pool *pool, int mt)
{
	struct page *page;
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	page = list_first_entry_or_null(&pool->items[mt], struct page, lru);
	if (!page) {
		mt = (mt + 1) % POOL_MIGRATETYPE_TYPES_SIZE;
		page = list_first_entry_or_null(&pool->items[mt], struct page, lru);
	}
	if (page) {
		pool->count[mt]--;
		list_del(&page->lru);
	}
	spin_unlock_irqrestore(&pool->lock, flags);

	if (pool->count[mt] < pool->low[mt])
		page_pool_wakeup_process();
	return page;
}

static int page_pool_fill(struct ux_page_pool *pool, int mt)
{
	struct page *page;

	if (!pool)
		return -1;
	page = alloc_pages(pool->gfp_mask, pool->order);
	if (!page)
		return -1;
	page_pool_add(pool, page, mt);
	return 0;
}

static int ux_page_pool_fillthread(void *p)
{
	int i, j, ret;
	const struct cpumask *little = oplus_sched_get_little_mask();

	if (little && !cpumask_empty(little))
		set_cpus_allowed_ptr(current, little);

	while (!kthread_should_stop()) {
		ret = wait_event_interruptible(kworkthread_waitq,
					       kworkthread_wait_flag == 1 ||
					       kthread_should_stop());
		if (kthread_should_stop())
			break;
		if (ret < 0)
			continue;

		kworkthread_wait_flag = 0;
		for (i = 0; i < NUM_ORDERS; i++) {
			struct ux_page_pool *pool = pools[i];

			if (!pool)
				continue;
			for (j = 0; j < POOL_MIGRATETYPE_TYPES_SIZE; j++) {
				while (!kthread_should_stop() &&
				       pool->count[j] < pool->high[j]) {
					if (page_pool_fill(pool, j) < 0)
						msleep(20);
				}
			}
		}
	}
	return 0;
}

static struct ux_page_pool *ux_page_pool_create(gfp_t gfp_mask,
						unsigned int order,
						unsigned int nr_pages)
{
	struct ux_page_pool *pool;
	int i;

	pool = kzalloc(sizeof(*pool), GFP_KERNEL);
	if (!pool)
		return ERR_PTR(-ENOMEM);

	pool->gfp_mask = gfp_mask;
	pool->order = order;
	spin_lock_init(&pool->lock);
	for (i = 0; i < POOL_MIGRATETYPE_TYPES_SIZE; i++) {
		pool->high[i] = (nr_pages / POOL_MIGRATETYPE_TYPES_SIZE) >> order;
		pool->low[i] = pool->high[i] / 2;
		INIT_LIST_HEAD(&pool->items[i]);
	}
	return pool;
}

static struct page *ux_alloc_from_pool(unsigned int order, int migratetype)
{
	struct page *page = NULL;
	int retries = 0;
	int idx = order_to_index(order);

	if (unlikely(!ux_page_pool_enabled) || idx < 0 || migratetype > MIGRATE_MOVABLE)
		return NULL;

	while (!page && retries < MAX_UXMEM_POOL_ALLOC_RETRIES) {
		page = page_pool_remove(pools[idx], migratetype);
		retries++;
	}
	if (!page)
		ux_pool_alloc_fail++;
	return page;
}

static bool ux_refill_pool(struct page *page, unsigned int order, int mt)
{
	int idx = order_to_index(order);

	if (unlikely(!ux_page_pool_enabled) || idx < 0 ||
	    mt >= POOL_MIGRATETYPE_TYPES_SIZE)
		return false;
	if (pools[idx]->count[mt] >= pools[idx]->high[mt])
		return false;
	page_pool_add(pools[idx], page, mt);
	return true;
}

static inline bool current_is_key_task(void)
{
	unsigned long im = oplus_get_im_flag(current);

	return test_task_ux(current) || rt_task(current) ||
	       test_bit(IM_FLAG_SURFACEFLINGER, &im) ||
	       test_bit(IM_FLAG_SYSTEMSERVER_PID, &im);
}

static void get_page_from_uxmempool(void *data, gfp_t gfp_mask, int order,
				    int alloc_flags, int migratetype,
				    struct page **p_page)
{
	struct page *page = NULL;
	int i;

	if (current_is_key_task() && !(gfp_mask & __GFP_DMA32)) {
		page = ux_alloc_from_pool(order, migratetype);
		if (page && !page_count(page)) {
			set_page_private(page, 0);
			set_page_count(page, 1);
			if (gfp_mask & __GFP_ZERO) {
				for (i = 0; i < (1 << order); i++)
					clear_highpage(page + i);
			}
		}
	}
	*p_page = page;
}

static void uxmempool_refill(void *data, struct page *page, int order,
			     int migratetype, bool *bypass)
{
	long free_pages = global_zone_page_state(NR_FREE_PAGES);

	if (migratetype <= MIGRATE_MOVABLE &&
	    page_zonenum(page) == ZONE_NORMAL &&
	    free_pages > (long)ux_low_wm_pages) {
		if (ux_refill_pool(page, order, migratetype))
			*bypass = true;
	}
}

static void kvmalloc_check_use_vmalloc(void *data, size_t size,
				       gfp_t *kmalloc_flags, bool *use_vmalloc)
{
	if (test_task_ux(current) && size > UXMEM_POOL_MAX_PAGES * PAGE_SIZE) {
		*kmalloc_flags &= ~__GFP_DIRECT_RECLAIM;
		*use_vmalloc = false;
	} else if (!test_task_ux(current) && size >= KMALLOC_MAX_PAGES * PAGE_SIZE) {
		*use_vmalloc = true;
	}
}

static void should_alloc_pages_retry(void *data, gfp_t gfp_mask, int order,
				     int *alloc_flags, int migratetype,
				     struct zone *preferred_zone,
				     struct page **p_page,
				     bool *should_alloc_retry)
{
	if (unlikely(test_task_ux(current)) && !in_interrupt() &&
	    preferred_zone->nr_reserved_highatomic >= (SZ_8M >> PAGE_SHIFT) &&
	    !(gfp_mask & __GFP_NORETRY))
		*should_alloc_retry = true;
	else
		*should_alloc_retry = false;
}

static void unreserve_highatomic_bypass(void *data, bool force,
					struct zone *zone,
					bool *skip_unreserve_highatomic)
{
	if (!force && zone->nr_reserved_highatomic <= (SZ_16M >> PAGE_SHIFT))
		*skip_unreserve_highatomic = true;
}

static void fill_pcplist_from_uxmempool(void *data, unsigned int order,
					struct per_cpu_pages *pcp,
					int migratetype, struct list_head *list)
{
	struct page *page;

	if (!current_is_key_task())
		return;
	page = ux_alloc_from_pool(order,
				  migratetype == get_cma_migrate_type() ?
				  MIGRATE_MOVABLE : migratetype);
	if (page) {
		list_add_tail(&page->lru, list);
		pcp->count += 1 << order;
	}
}

static ssize_t ux_page_pool_write(struct file *file, const char __user *buff,
				  size_t len, loff_t *ppos)
{
	char kbuf[PARA_BUF_LEN] = {0};
	char *str;
	int high_0, high_1, i;
	unsigned long flags;

	if (len == 0 || len > PARA_BUF_LEN - 1)
		return -EINVAL;
	if (copy_from_user(kbuf, buff, len))
		return -EFAULT;
	kbuf[len] = '\0';
	str = strstrip(kbuf);

	if (sscanf(str, "%d %d", &high_0, &high_1) == 2 && high_0 >= 0 && high_1 >= 0) {
		for (i = 0; i < POOL_MIGRATETYPE_TYPES_SIZE; i++) {
			spin_lock_irqsave(&pools[0]->lock, flags);
			pools[0]->high[i] = high_0 / POOL_MIGRATETYPE_TYPES_SIZE;
			pools[0]->low[i] = pools[0]->high[i] / 2;
			spin_unlock_irqrestore(&pools[0]->lock, flags);

			spin_lock_irqsave(&pools[1]->lock, flags);
			pools[1]->high[i] = high_1 / POOL_MIGRATETYPE_TYPES_SIZE;
			pools[1]->low[i] = pools[1]->high[i] / 2;
			spin_unlock_irqrestore(&pools[1]->lock, flags);
		}
		return len;
	}
	if (strstr(str, "fillthread_pause")) {
		fillthread_enabled = false;
		return len;
	}
	if (strstr(str, "fillthread_resume")) {
		fillthread_enabled = true;
		page_pool_wakeup_process();
		return len;
	}
	return -EINVAL;
}

static ssize_t ux_page_pool_read(struct file *file, char __user *buffer,
				 size_t count, loff_t *off)
{
	char kbuf[PARA_BUF_LEN];
	int len = 0, i, j;

	for (i = 0; i < NUM_ORDERS; i++) {
		for (j = 0; j < POOL_MIGRATETYPE_TYPES_SIZE; j++) {
			len += scnprintf(kbuf + len, sizeof(kbuf) - len,
					 "order:%u migratetype:%d low:%d high:%d count:%d\n",
					 pools[i]->order, j, pools[i]->low[j],
					 pools[i]->high[j], pools[i]->count[j]);
		}
	}
	len += scnprintf(kbuf + len, sizeof(kbuf) - len,
			 "alloc_fail:%lu fillthread:%s\n",
			 ux_pool_alloc_fail,
			 fillthread_enabled ? "running" : "paused");
	return simple_read_from_buffer(buffer, count, off, kbuf, len);
}

static const struct proc_ops ux_page_pool_fops = {
	.proc_write	= ux_page_pool_write,
	.proc_read	= ux_page_pool_read,
	.proc_lseek	= default_llseek,
};

static int __init uxmem_opt_init(void)
{
	struct sysinfo si;
	int i, ret;

	if (!enable)
		return 0;

	si_meminfo(&si);
	ux_low_wm_pages = max_t(unsigned long, si.totalram / 20, 1UL);

	for (i = 0; i < NUM_ORDERS; i++) {
		pools[i] = ux_page_pool_create((GFP_HIGHUSER | __GFP_ZERO |
						__GFP_NOWARN | __GFP_NORETRY) &
					       ~__GFP_RECLAIM,
					       orders[i], page_pool_nr_pages[i]);
		if (IS_ERR(pools[i])) {
			while (--i >= 0)
				kfree(pools[i]);
			return -ENOMEM;
		}
	}
	ux_page_pool_enabled = true;
	init_waitqueue_head(&kworkthread_waitq);
	fillthread_enabled = true;
	ux_page_pool_tsk = kthread_run(ux_page_pool_fillthread, NULL, UX_PAGE_POOL_NAME);
	if (!IS_ERR(ux_page_pool_tsk))
		page_pool_wakeup_process();
	else
		ux_page_pool_tsk = NULL;

	ux_page_pool_entry = proc_create("oplus_mem/ux_page_pool", 0666, NULL,
					 &ux_page_pool_fops);
	if (!ux_page_pool_entry) {
		struct proc_dir_entry *root = proc_mkdir("oplus_mem", NULL);

		ux_page_pool_entry = proc_create("ux_page_pool", 0666, root,
						 &ux_page_pool_fops);
	}

	ret = register_trace_android_vh_alloc_pages_reclaim_bypass(get_page_from_uxmempool, NULL);
	if (ret)
		pr_warn("alloc_pages_reclaim_bypass failed: %d\n", ret);
	ret = register_trace_android_vh_free_unref_page_bypass(uxmempool_refill, NULL);
	if (ret)
		pr_warn("free_unref_page_bypass failed: %d\n", ret);
	ret = register_trace_android_vh_kvmalloc_node_use_vmalloc(kvmalloc_check_use_vmalloc, NULL);
	if (ret)
		pr_warn("kvmalloc_node_use_vmalloc failed: %d\n", ret);
	ret = register_trace_android_vh_should_alloc_pages_retry(should_alloc_pages_retry, NULL);
	if (ret)
		pr_warn("should_alloc_pages_retry failed: %d\n", ret);
	ret = register_trace_android_vh_unreserve_highatomic_bypass(unreserve_highatomic_bypass, NULL);
	if (ret)
		pr_warn("unreserve_highatomic_bypass failed: %d\n", ret);
	ret = register_trace_android_vh_rmqueue_bulk_bypass(fill_pcplist_from_uxmempool, NULL);
	if (ret)
		pr_warn("rmqueue_bulk_bypass failed: %d\n", ret);

	pr_info("init done\n");
	return 0;
}

static void __exit uxmem_opt_exit(void)
{
	int i;

	unregister_trace_android_vh_rmqueue_bulk_bypass(fill_pcplist_from_uxmempool, NULL);
	unregister_trace_android_vh_unreserve_highatomic_bypass(unreserve_highatomic_bypass, NULL);
	unregister_trace_android_vh_should_alloc_pages_retry(should_alloc_pages_retry, NULL);
	unregister_trace_android_vh_kvmalloc_node_use_vmalloc(kvmalloc_check_use_vmalloc, NULL);
	unregister_trace_android_vh_free_unref_page_bypass(uxmempool_refill, NULL);
	unregister_trace_android_vh_alloc_pages_reclaim_bypass(get_page_from_uxmempool, NULL);
	ux_page_pool_enabled = false;
	if (ux_page_pool_tsk)
		kthread_stop(ux_page_pool_tsk);
	if (ux_page_pool_entry)
		proc_remove(ux_page_pool_entry);
	for (i = 0; i < NUM_ORDERS; i++)
		kfree(pools[i]);
}

module_init(uxmem_opt_init);
module_exit(uxmem_opt_exit);

MODULE_DESCRIPTION("Oplus uxmem_opt adapted for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
