/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Built-in SM6225 (4+4) Oplus frame_boost / scheduler root API for Linux 6.18.
 */
#ifndef _SOC_OPLUS_FRAME_BOOST_API_H_
#define _SOC_OPLUS_FRAME_BOOST_API_H_

#include <linux/types.h>
#include <linux/sched.h>
#include <linux/cpumask.h>

struct proc_dir_entry;

int fbg_set_stune_boost(int value, int group_id, int type);
int fbg_get_stune_boost(int group_id, int type);
bool fbg_is_frame_task(struct task_struct *task);
unsigned int fbg_get_boost_uclamp(struct task_struct *task);
void oplus_fbg_notify_scene(unsigned int scene);
void oplus_fbg_set_sa_owns_uclamp(bool owned);
struct proc_dir_entry *oplus_sched_get_root_dir(void);
const struct cpumask *oplus_fbg_get_big_mask(void);
const struct cpumask *oplus_fbg_get_little_mask(void);

#endif /* _SOC_OPLUS_FRAME_BOOST_API_H_ */
