/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _UXMEM_OPT_H
#define _UXMEM_OPT_H

#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/gfp.h>

enum POOL_MIGRATETYPE {
	POOL_MIGRATETYPE_UNMOVABLE,
	POOL_MIGRATETYPE_MOVABLE,
	POOL_MIGRATETYPE_TYPES_SIZE
};

struct ux_page_pool {
	int low[POOL_MIGRATETYPE_TYPES_SIZE];
	int high[POOL_MIGRATETYPE_TYPES_SIZE];
	int count[POOL_MIGRATETYPE_TYPES_SIZE];
	struct list_head items[POOL_MIGRATETYPE_TYPES_SIZE];
	spinlock_t lock;
	unsigned int order;
	gfp_t gfp_mask;
};

#endif /* _UXMEM_OPT_H */
