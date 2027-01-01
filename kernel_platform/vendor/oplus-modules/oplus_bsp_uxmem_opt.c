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
#include <linux/atomic.h>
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

/* Conservative pool for 5.5 GiB RAM (16M order-0 + 2M order-1) */
static const unsigned int orders[] = { 0, 1 };
static const unsigned int page_pool_nr_pages[] = {
	(SZ_16M >> PAGE_SHIFT),
	(SZ_2M >> PAGE_SHIFT),
};
#define NUM_ORDERS ARRAY_SIZE(orders)

static struct ux_page_pool *pools[NUM_ORDERS];
static struct task_struct *ux_page_pool_tsk;
static wait_queue_head_t kworkthread_waitq;
static atomic_t kworkthread_wait_flag = ATOMIC_INIT(0);
static bool ux_page_pool_enabled;
static bool fillthread_enabled;
static atomic_long_t ux_pool_alloc_fail = ATOMIC_LONG_INIT(0);
static unsigned long ux_low_wm_pages;
static struct proc_dir_entry *ux_page_pool_entry;

static bool enable = true;
module_param(enable, bool, 0644);

static inline int order_to_index(unsigned int order)
{
	return (order < NUM_ORDERS) ? (int)order : -1;
}

static void page_pool_wakeup_process(void)
{
	if (unlikely(!READ_ONCE(ux_page_pool_enabled)) || !READ_ONCE(fillthread_enabled))
		return;
	atomic_set(&kworkthread_wait_flag, 1);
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
	bool need_fill;

	spin_lock_irqsave(&pool->lock, flags);
	page = list_first_entry_or_null(&pool->items[mt], struct page, lru);
	if (page) {
		pool->count[mt]--;
		list_del(&page->lru);
		need_fill = (pool->count[mt] < pool->low[mt]);
	} else {
		need_fill = true;
	}
	spin_unlock_irqrestore(&pool->lock, flags);

	if (need_fill)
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
					       atomic_read(&kworkthread_wait_flag) == 1 ||
					       kthread_should_stop());
		if (kthread_should_stop())
			break;
		if (ret < 0)
			continue;

		atomic_set(&kworkthread_wait_flag, 0);
		if (!READ_ONCE(fillthread_enabled))
			continue;
		/* Back off when free pages drop below 5% so kswapd0/MGLRU aren't fought. */
		if (global_zone_page_state(NR_FREE_PAGES) < READ_ONCE(ux_low_wm_pages))
			continue;

		for (i = 0; i < NUM_ORDERS; i++) {
			struct ux_page_pool *pool = pools[i];

			if (!pool)
				continue;
			for (j = 0; j < POOL_MIGRATETYPE_TYPES_SIZE; j++) {
				while (!kthread_should_stop() &&
				       READ_ONCE(fillthread_enabled) &&
				       READ_ONCE(pool->count[j]) < READ_ONCE(pool->high[j])) {
					if (global_zone_page_state(NR_FREE_PAGES) <
					    READ_ONCE(ux_low_wm_pages))
						break;
					if (page_pool_fill(pool, j) < 0) {
						msleep(50);
						break;
					}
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
		if (i == POOL_MIGRATETYPE_MOVABLE) {
			pool->high[i] = (nr_pages / POOL_MIGRATETYPE_TYPES_SIZE) >> order;
			pool->low[i] = pool->high[i] / 2;
		} else {
			pool->high[i] = 0;
			pool->low[i] = 0;
		}
		INIT_LIST_HEAD(&pool->items[i]);
	}
	return pool;
}

static struct page *ux_alloc_from_pool(unsigned int order, int migratetype)
{
	struct page *page = NULL;
	int retries = 0;
	int idx = order_to_index(order);

	if (unlikely(!READ_ONCE(ux_page_pool_enabled)) || idx < 0 ||
	    migratetype < 0 || migratetype >= POOL_MIGRATETYPE_TYPES_SIZE)
		return NULL;

	while (!page && retries < MAX_UXMEM_POOL_ALLOC_RETRIES) {
		page = page_pool_remove(pools[idx], migratetype);
		retries++;
	}
	if (!page)
		atomic_long_inc(&ux_pool_alloc_fail);
	return page;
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
	int pool_mt;

	if (likely((unsigned int)order >= NUM_ORDERS) ||
	    in_interrupt() ||
	    (gfp_mask & (__GFP_DMA32 | __GFP_DMA | __GFP_HIGHMEM | __GFP_COMP | __GFP_ACCOUNT)))
		return;
	/* Pool pages are allocated with GFP_HIGHUSER (__GFP_MOVABLE): never hand them to unmovable callers. */
	if (migratetype != MIGRATE_MOVABLE || !(gfp_mask & __GFP_MOVABLE))
		return;
	if (!current_is_key_task())
		return;

	pool_mt = POOL_MIGRATETYPE_MOVABLE;
	page = ux_alloc_from_pool(order, pool_mt);
	if (!page)
		return;

	/* Pool pages are always freshly allocated with __GFP_ZERO; no double clear. */
	*p_page = page;
}

static void kvmalloc_check_use_vmalloc(void *data, size_t size,
				       gfp_t *kmalloc_flags, bool *use_vmalloc)
{
	if (!test_task_ux(current) && size >= KMALLOC_MAX_PAGES * PAGE_SIZE)
		*use_vmalloc = true;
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
		if (!pools[0] || !pools[1])
			return -ENODEV;
		/* Cap pool sizes safely for 5.5 GiB RAM (max 64M order-0, 16M order-1). */
		high_0 = min_t(int, high_0, (SZ_64M >> PAGE_SHIFT));
		high_1 = min_t(int, high_1, (SZ_16M >> PAGE_SHIFT));
		for (i = 0; i < POOL_MIGRATETYPE_TYPES_SIZE; i++) {
			int h0 = (i == POOL_MIGRATETYPE_MOVABLE) ? (high_0 / POOL_MIGRATETYPE_TYPES_SIZE) : 0;
			int h1 = (i == POOL_MIGRATETYPE_MOVABLE) ? (high_1 / POOL_MIGRATETYPE_TYPES_SIZE) : 0;

			spin_lock_irqsave(&pools[0]->lock, flags);
			pools[0]->high[i] = h0;
			pools[0]->low[i] = h0 / 2;
			spin_unlock_irqrestore(&pools[0]->lock, flags);

			spin_lock_irqsave(&pools[1]->lock, flags);
			pools[1]->high[i] = h1;
			pools[1]->low[i] = h1 / 2;
			spin_unlock_irqrestore(&pools[1]->lock, flags);
		}
		return len;
	}
	if (strstr(str, "fillthread_pause")) {
		WRITE_ONCE(fillthread_enabled, false);
		return len;
	}
	if (strstr(str, "fillthread_resume")) {
		WRITE_ONCE(fillthread_enabled, true);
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
		if (!pools[i])
			continue;
		for (j = 0; j < POOL_MIGRATETYPE_TYPES_SIZE; j++) {
			len += scnprintf(kbuf + len, sizeof(kbuf) - len,
					 "order:%u migratetype:%d low:%d high:%d count:%d\n",
					 pools[i]->order, j,
					 READ_ONCE(pools[i]->low[j]),
					 READ_ONCE(pools[i]->high[j]),
					 READ_ONCE(pools[i]->count[j]));
		}
	}
	len += scnprintf(kbuf + len, sizeof(kbuf) - len,
			 "alloc_fail:%ld fillthread:%s\n",
			 atomic_long_read(&ux_pool_alloc_fail),
			 READ_ONCE(fillthread_enabled) ? "running" : "paused");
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
	ret = register_trace_android_vh_kvmalloc_node_use_vmalloc(kvmalloc_check_use_vmalloc, NULL);
	if (ret)
		pr_warn("kvmalloc_node_use_vmalloc failed: %d\n", ret);

	return 0;
}

static void __exit uxmem_opt_exit(void)
{
	int i;

	unregister_trace_android_vh_kvmalloc_node_use_vmalloc(kvmalloc_check_use_vmalloc, NULL);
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
