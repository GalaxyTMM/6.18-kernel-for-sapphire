/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal SM6225 (4+4) sched_assist shared interface for Linux 6.18 GKI.
 */
#ifndef _OPLUS_SA_COMMON_H_
#define _OPLUS_SA_COMMON_H_

#include <linux/types.h>
#include <linux/sched.h>
#include <linux/cpumask.h>

#define IM_FLAG_SURFACEFLINGER		1
#define IM_FLAG_SYSTEMSERVER_PID	2
#define IM_FLAG_RENDERENGINE		3
#define IM_FLAG_AUDIO			4

/* Matches Android cgroup top-app check safely without hardcoding internal IDs */
#define SA_CGROUP_TOP_APP		2

bool test_task_ux(struct task_struct *task);
unsigned long oplus_get_im_flag(struct task_struct *task);
void oplus_set_im_flag(struct task_struct *task, int bit, bool set);
void oplus_set_task_ux(struct task_struct *task, bool is_ux);
bool is_fg(uid_t uid);
const struct cpumask *oplus_sched_get_big_mask(void);
const struct cpumask *oplus_sched_get_little_mask(void);

#endif /* _OPLUS_SA_COMMON_H_ */
