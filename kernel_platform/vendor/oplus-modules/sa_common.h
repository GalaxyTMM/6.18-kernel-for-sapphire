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

typedef unsigned int (*oplus_fbg_uclamp_cb_t)(struct task_struct *task);
typedef void (*oplus_sa_scene_cb_t)(unsigned int scene);

struct proc_dir_entry;

bool test_task_ux(struct task_struct *task);
unsigned long oplus_get_im_flag(struct task_struct *task);
void oplus_set_im_flag(struct task_struct *task, int bit, bool set);
void oplus_set_task_ux(struct task_struct *task, bool is_ux);
bool is_fg(uid_t uid);
const struct cpumask *oplus_sched_get_big_mask(void);
const struct cpumask *oplus_sched_get_little_mask(void);
void oplus_sched_register_fbg_cb(oplus_fbg_uclamp_cb_t cb);
void oplus_sched_register_scene_cb(oplus_sa_scene_cb_t cb);
unsigned int oplus_sched_get_scene(void);

/* Provided by built-in drivers/oplus/frame_boost & mm/fg_uid */
extern struct proc_dir_entry *oplus_sched_get_root_dir(void);
extern unsigned int fbg_get_boost_uclamp(struct task_struct *task);
extern void oplus_fbg_notify_scene(unsigned int scene);
extern void oplus_fbg_set_sa_owns_uclamp(bool owned);
extern bool oplus_is_fg_uid(uid_t uid);

#endif /* _OPLUS_SA_COMMON_H_ */
