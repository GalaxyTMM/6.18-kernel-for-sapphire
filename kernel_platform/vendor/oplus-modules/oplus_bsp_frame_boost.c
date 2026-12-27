// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus frame_boost ported to SM6225 (4+4 A53+A73) / Linux 6.18 GKI (EEVDF).
 *
 * Adapted from OnePlusOSS frame_boost_V1 / multi_rtg interfaces without
 * mutating GKI task_struct ABI or hardcoding 3-cluster SM8550 topology.
 *
 * Interfaces:
 *   /proc/sys/fbg/{frame_boost_enabled,frame_boost_debug,slide_boost_enabled,
 *                  input_boost_enabled,input_boost_duration_ms,slide_min_util,
 *                  target_fps,ed_task_mid_duration,ed_task_max_duration,
 *                  ed_task_timeout_duration,ed_task_mid_util,ed_task_max_util,
 *                  sf_freq_gpu,sf_migr_gpu}
 *   /proc/oplus_scheduler/frame_boost/{frame_group_tasks,frame_group_info}
 */
#define pr_fmt(fmt) "oplus_frame_boost: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sysctl.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/hashtable.h>
#include <linux/jump_label.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/cpumask.h>
#include <linux/string.h>
#include <linux/atomic.h>
#include <trace/hooks/sched.h>
#include "sa_common.h"

#define FBG_HASH_BITS		7
#define FBG_MAX_GROUP_TASKS	64

/* OnePlusOSS frame_boost stune/boost types kept for compatibility */
enum fbg_boost_type {
	BOOST_ED_TASK_MID_DURATION = 0,
	BOOST_ED_TASK_MAX_DURATION,
	BOOST_ED_TASK_TIME_OUT_DURATION,
	BOOST_ED_TASK_MID_UTIL,
	BOOST_ED_TASK_MAX_UTIL,
	BOOST_SF_FREQ_GPU,
	BOOST_SF_MIGR_GPU,
	BOOST_MAX_TYPE,
};

struct fbg_task_entry {
	pid_t pid;
	u64 frame_start_ns;
	struct hlist_node hnode;
	struct rcu_head rcu;
};

static DEFINE_HASHTABLE(fbg_task_ht, FBG_HASH_BITS);
static DEFINE_SPINLOCK(fbg_task_lock);
static unsigned int fbg_task_cnt;
static DEFINE_STATIC_KEY_FALSE(fbg_has_tasks);

static unsigned int sysctl_frame_boost_enable = 1;
static unsigned int sysctl_frame_boost_debug;
static unsigned int sysctl_slide_boost_enabled;
static unsigned int sysctl_input_boost_enabled;
static unsigned int sysctl_input_boost_duration_ms = 600;
static unsigned int sysctl_slide_min_util = 280;
static unsigned int sysctl_target_fps = 120;
static unsigned int sysctl_scene_boost_active;

static int stune_boost[BOOST_MAX_TYPE] = {
	[BOOST_ED_TASK_MID_DURATION]		= 60,  /* 0.60 * frame window */
	[BOOST_ED_TASK_MAX_DURATION]		= 80,  /* 0.80 * frame window */
	[BOOST_ED_TASK_TIME_OUT_DURATION]	= 200, /* 2.00 * frame window */
	[BOOST_ED_TASK_MID_UTIL]		= 480, /* 120 Hz mid ED floor */
	[BOOST_ED_TASK_MAX_UTIL]		= 760, /* 120 Hz urgent ED floor */
	[BOOST_SF_FREQ_GPU]			= 30,
	[BOOST_SF_MIGR_GPU]			= 30,
};

static int g_fps_min = 30;
static int g_fps_max = 120;
static int g_pct_min;
static int g_pct_max = 300;
static int g_util_min;
static int g_util_max = SCHED_CAPACITY_SCALE;
static int g_dur_min = 50;
static int g_dur_max = 3000;
static int g_bool_max = 1;

static struct hrtimer fbg_input_timer;
static struct hrtimer fbg_scene_timer;
static struct ctl_table_header *fbg_sysctl_hdr;
static struct proc_dir_entry *fbg_proc_dir;
static atomic64_t fbg_ed_mid_hits = ATOMIC64_INIT(0);
static atomic64_t fbg_ed_max_hits = ATOMIC64_INIT(0);
static atomic64_t fbg_big_steers = ATOMIC64_INIT(0);

static inline u64 fbg_frame_window_ns(void)
{
	unsigned int fps = READ_ONCE(sysctl_target_fps);

	if (fps < 30)
		fps = 60;
	else if (fps > 144)
		fps = 120;
	/* 120 Hz -> 8,333,333 ns; 90 Hz -> 11,111,111 ns; 60 Hz -> 16,666,666 ns */
	return div_u64(NSEC_PER_SEC, fps);
}

static inline bool fbg_comm_is_sf(const struct task_struct *p)
{
	const char *c = p->comm;

	switch (c[0]) {
	case 's':
		return !strncmp(c, "surfaceflinger", 14);
	case 'c':
		return !strncmp(c, "composer", 8);
	case 'R':
		return !strncmp(c, "RenderEngine", 12);
	default:
		return false;
	}
}

static inline bool fbg_comm_is_ui(const struct task_struct *p)
{
	const char *c = p->comm;

	switch (c[0]) {
	case 'R':
		return !strncmp(c, "RenderThread", 12) ||
		       !strncmp(c, "RenderEngine", 12);
	case 's':
		return !strncmp(c, "surfaceflinger", 14);
	case 'c':
		return !strncmp(c, "composer", 8);
	case 'h':
		return !strncmp(c, "hwuiTask", 8);
	default:
		return false;
	}
}

static struct fbg_task_entry *fbg_find_locked(pid_t pid)
{
	struct fbg_task_entry *e;

	hash_for_each_possible(fbg_task_ht, e, hnode, pid) {
		if (e->pid == pid)
			return e;
	}
	return NULL;
}

static inline struct fbg_task_entry *fbg_find_rcu(pid_t pid)
{
	struct fbg_task_entry *e;

	hash_for_each_possible_rcu(fbg_task_ht, e, hnode, pid) {
		if (e->pid == pid)
			return e;
	}
	return NULL;
}

bool fbg_is_frame_task(struct task_struct *p)
{
	struct fbg_task_entry *e;
	bool found = false;

	if (unlikely(!p))
		return false;
	if (likely(!static_branch_unlikely(&fbg_has_tasks)))
		return false;

	rcu_read_lock();
	e = fbg_find_rcu(p->pid);
	found = (e != NULL);
	rcu_read_unlock();
	return found;
}
EXPORT_SYMBOL_GPL(fbg_is_frame_task);

void fbg_set_stune_boost(int value, unsigned int type)
{
	if (type >= BOOST_MAX_TYPE)
		return;
	WRITE_ONCE(stune_boost[type], value);
}
EXPORT_SYMBOL_GPL(fbg_set_stune_boost);

int fbg_get_stune_boost(unsigned int type)
{
	if (type >= BOOST_MAX_TYPE)
		return 0;
	return READ_ONCE(stune_boost[type]);
}
EXPORT_SYMBOL_GPL(fbg_get_stune_boost);

static inline bool fbg_boost_active(void)
{
	return READ_ONCE(sysctl_input_boost_enabled) ||
	       READ_ONCE(sysctl_slide_boost_enabled) ||
	       READ_ONCE(sysctl_scene_boost_active);
}

unsigned int fbg_get_boost_uclamp(struct task_struct *p)
{
	struct fbg_task_entry *e;
	bool in_group = false, is_sf, is_ui;
	unsigned int boost = 0;
	u64 start_ns = 0;

	if (unlikely(!READ_ONCE(sysctl_frame_boost_enable) || !p))
		return 0;

	is_sf = fbg_comm_is_sf(p);
	is_ui = is_sf || fbg_comm_is_ui(p);

	if (static_branch_unlikely(&fbg_has_tasks)) {
		rcu_read_lock();
		e = fbg_find_rcu(p->pid);
		if (e) {
			in_group = true;
			start_ns = READ_ONCE(e->frame_start_ns);
		}
		rcu_read_unlock();
	}

	if (!in_group && !is_ui && !test_task_ux(p))
		return 0;

	if (fbg_boost_active()) {
		unsigned int slide_util = READ_ONCE(sysctl_slide_min_util);

		boost = is_sf ? max_t(unsigned int, slide_util, 320U) : slide_util;
	}

	/* Early-deadline escalation strictly inside the current 120/60 Hz frame window */
	if (in_group) {
		u64 now = ktime_get_ns();
		u64 win = fbg_frame_window_ns();
		u64 timeout_ns = div_u64(win * READ_ONCE(stune_boost[BOOST_ED_TASK_TIME_OUT_DURATION]), 100);
		u64 elapsed;

		if (!start_ns || (now - start_ns) > timeout_ns) {
			rcu_read_lock();
			e = fbg_find_rcu(p->pid);
			if (e)
				WRITE_ONCE(e->frame_start_ns, now);
			rcu_read_unlock();
		} else {
			u64 mid_ns = div_u64(win * READ_ONCE(stune_boost[BOOST_ED_TASK_MID_DURATION]), 100);
			u64 max_ns = div_u64(win * READ_ONCE(stune_boost[BOOST_ED_TASK_MAX_DURATION]), 100);

			elapsed = now - start_ns;
			if (elapsed >= max_ns) {
				unsigned int u = READ_ONCE(stune_boost[BOOST_ED_TASK_MAX_UTIL]);

				if (u > boost) {
					boost = u;
					atomic64_inc(&fbg_ed_max_hits);
				}
			} else if (elapsed >= mid_ns) {
				unsigned int u = READ_ONCE(stune_boost[BOOST_ED_TASK_MID_UTIL]);

				if (u > boost) {
					boost = u;
					atomic64_inc(&fbg_ed_mid_hits);
				}
			}
		}
	}

	return min_t(unsigned int, boost, SCHED_CAPACITY_SCALE);
}
EXPORT_SYMBOL_GPL(fbg_get_boost_uclamp);

static void fbg_select_task_rq_fair(void *data, struct task_struct *p,
				    int prev_cpu, int sd_flag, int wake_flags,
				    int *new_cpu)
{
	const struct cpumask *big;
	int cpu;

	if (likely(!READ_ONCE(sysctl_frame_boost_enable) || !p || !new_cpu))
		return;
	if (!fbg_boost_active() && !static_branch_unlikely(&fbg_has_tasks))
		return;
	if (!fbg_comm_is_ui(p) && !fbg_is_frame_task(p))
		return;

	big = oplus_sched_get_big_mask();
	if (unlikely(!big || cpumask_empty(big)))
		return;

	/* Preserve L1/L2 cache locality if already on an allowed online A73 core. */
	if (prev_cpu >= 0 && prev_cpu < nr_cpu_ids &&
	    cpumask_test_cpu(prev_cpu, big) && cpu_online(prev_cpu) &&
	    cpumask_test_cpu(prev_cpu, p->cpus_ptr)) {
		*new_cpu = prev_cpu;
		return;
	}

	for_each_cpu_and(cpu, big, p->cpus_ptr) {
		if (!cpu_online(cpu))
			continue;
		if (available_idle_cpu(cpu)) {
			*new_cpu = cpu;
			atomic64_inc(&fbg_big_steers);
			return;
		}
	}
}

static enum hrtimer_restart fbg_input_timeout(struct hrtimer *timer)
{
	WRITE_ONCE(sysctl_input_boost_enabled, 0);
	return HRTIMER_NORESTART;
}

static enum hrtimer_restart fbg_scene_timeout(struct hrtimer *timer)
{
	WRITE_ONCE(sysctl_scene_boost_active, 0);
	return HRTIMER_NORESTART;
}

static void fbg_on_sched_assist_scene(unsigned int scene)
{
	if (!READ_ONCE(sysctl_frame_boost_enable))
		return;

	if (scene) {
		WRITE_ONCE(sysctl_scene_boost_active, 1);
		hrtimer_start(&fbg_scene_timer, ms_to_ktime(250), HRTIMER_MODE_REL);
	} else {
		hrtimer_cancel(&fbg_scene_timer);
		WRITE_ONCE(sysctl_scene_boost_active, 0);
	}
}

static int fbg_input_boost_handler(const struct ctl_table *table, int write,
				   void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	if (READ_ONCE(sysctl_input_boost_enabled)) {
		unsigned int ms = READ_ONCE(sysctl_input_boost_duration_ms);

		if (ms < 50)
			ms = 50;
		hrtimer_start(&fbg_input_timer, ms_to_ktime(ms), HRTIMER_MODE_REL);
	} else {
		hrtimer_cancel(&fbg_input_timer);
	}
	return 0;
}

static int fbg_slide_boost_handler(const struct ctl_table *table, int write,
				   void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	if (READ_ONCE(sysctl_slide_boost_enabled) &&
	    READ_ONCE(sysctl_input_boost_enabled)) {
		hrtimer_cancel(&fbg_input_timer);
		WRITE_ONCE(sysctl_input_boost_enabled, 0);
	}
	return 0;
}

static const struct ctl_table fbg_ctl_table[] = {
	{
		.procname	= "frame_boost_enabled",
		.data		= &sysctl_frame_boost_enable,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_util_min,
		.extra2		= &g_bool_max,
	},
	{
		.procname	= "frame_boost_debug",
		.data		= &sysctl_frame_boost_debug,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_util_min,
		.extra2		= &g_bool_max,
	},
	{
		.procname	= "slide_boost_enabled",
		.data		= &sysctl_slide_boost_enabled,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0664,
		.proc_handler	= fbg_slide_boost_handler,
		.extra1		= &g_util_min,
		.extra2		= &g_bool_max,
	},
	{
		.procname	= "input_boost_enabled",
		.data		= &sysctl_input_boost_enabled,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0664,
		.proc_handler	= fbg_input_boost_handler,
		.extra1		= &g_util_min,
		.extra2		= &g_bool_max,
	},
	{
		.procname	= "input_boost_duration_ms",
		.data		= &sysctl_input_boost_duration_ms,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_dur_min,
		.extra2		= &g_dur_max,
	},
	{
		.procname	= "slide_min_util",
		.data		= &sysctl_slide_min_util,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_util_min,
		.extra2		= &g_util_max,
	},
	{
		.procname	= "target_fps",
		.data		= &sysctl_target_fps,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_fps_min,
		.extra2		= &g_fps_max,
	},
	{
		.procname	= "ed_task_mid_duration",
		.data		= &stune_boost[BOOST_ED_TASK_MID_DURATION],
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_pct_min,
		.extra2		= &g_pct_max,
	},
	{
		.procname	= "ed_task_max_duration",
		.data		= &stune_boost[BOOST_ED_TASK_MAX_DURATION],
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_pct_min,
		.extra2		= &g_pct_max,
	},
	{
		.procname	= "ed_task_timeout_duration",
		.data		= &stune_boost[BOOST_ED_TASK_TIME_OUT_DURATION],
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_pct_min,
		.extra2		= &g_pct_max,
	},
	{
		.procname	= "ed_task_mid_util",
		.data		= &stune_boost[BOOST_ED_TASK_MID_UTIL],
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_util_min,
		.extra2		= &g_util_max,
	},
	{
		.procname	= "ed_task_max_util",
		.data		= &stune_boost[BOOST_ED_TASK_MAX_UTIL],
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_util_min,
		.extra2		= &g_util_max,
	},
	{
		.procname	= "sf_freq_gpu",
		.data		= &stune_boost[BOOST_SF_FREQ_GPU],
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_pct_min,
		.extra2		= &g_pct_max,
	},
	{
		.procname	= "sf_migr_gpu",
		.data		= &stune_boost[BOOST_SF_MIGR_GPU],
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &g_pct_min,
		.extra2		= &g_pct_max,
	},
};

static int fbg_group_info_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	struct fbg_task_entry *e;
	int bkt;
	const struct cpumask *little = oplus_sched_get_little_mask();
	const struct cpumask *big = oplus_sched_get_big_mask();

	seq_printf(m,
		   "enabled=%u fps=%u window_ns=%llu slide=%u input=%u scene=%u "
		   "slide_min_util=%u ed_mid=%u%%/%d ed_max=%u%%/%d timeout=%u%% "
		   "little=%*pbl big=%*pbl group_cnt=%u ed_mid_hits=%lld ed_max_hits=%lld big_steers=%lld\n",
		   READ_ONCE(sysctl_frame_boost_enable),
		   READ_ONCE(sysctl_target_fps),
		   fbg_frame_window_ns(),
		   READ_ONCE(sysctl_slide_boost_enabled),
		   READ_ONCE(sysctl_input_boost_enabled),
		   READ_ONCE(sysctl_scene_boost_active),
		   READ_ONCE(sysctl_slide_min_util),
		   READ_ONCE(stune_boost[BOOST_ED_TASK_MID_DURATION]),
		   READ_ONCE(stune_boost[BOOST_ED_TASK_MID_UTIL]),
		   READ_ONCE(stune_boost[BOOST_ED_TASK_MAX_DURATION]),
		   READ_ONCE(stune_boost[BOOST_ED_TASK_MAX_UTIL]),
		   READ_ONCE(stune_boost[BOOST_ED_TASK_TIME_OUT_DURATION]),
		   cpumask_pr_args(little),
		   cpumask_pr_args(big),
		   READ_ONCE(fbg_task_cnt),
		   (long long)atomic64_read(&fbg_ed_mid_hits),
		   (long long)atomic64_read(&fbg_ed_max_hits),
		   (long long)atomic64_read(&fbg_big_steers));

	spin_lock_irqsave(&fbg_task_lock, flags);
	hash_for_each(fbg_task_ht, bkt, e, hnode) {
		seq_printf(m, "pid=%d\n", e->pid);
	}
	spin_unlock_irqrestore(&fbg_task_lock, flags);
	return 0;
}

static int fbg_group_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, fbg_group_info_show, NULL);
}

static const struct proc_ops fbg_group_info_fops = {
	.proc_open	= fbg_group_info_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int fbg_group_tasks_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	struct fbg_task_entry *e;
	int bkt;

	spin_lock_irqsave(&fbg_task_lock, flags);
	hash_for_each(fbg_task_ht, bkt, e, hnode) {
		seq_printf(m, "%d\n", e->pid);
	}
	spin_unlock_irqrestore(&fbg_task_lock, flags);
	return 0;
}

static int fbg_group_tasks_open(struct inode *inode, struct file *file)
{
	return single_open(file, fbg_group_tasks_show, NULL);
}

static ssize_t fbg_group_tasks_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	char kbuf[64];
	pid_t pid;
	int add;
	unsigned long flags;
	struct fbg_task_entry *e;
	bool inc_key = false, dec_key = false;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	if (sscanf(kbuf, "%d %d", &pid, &add) != 2 || pid <= 0)
		return -EINVAL;

	spin_lock_irqsave(&fbg_task_lock, flags);
	e = fbg_find_locked(pid);
	if (add && !e) {
		if (fbg_task_cnt < FBG_MAX_GROUP_TASKS) {
			e = kzalloc(sizeof(*e), GFP_ATOMIC);
			if (e) {
				e->pid = pid;
				e->frame_start_ns = ktime_get_ns();
				hash_add_rcu(fbg_task_ht, &e->hnode, pid);
				if (++fbg_task_cnt == 1)
					inc_key = true;
			}
		}
	} else if (!add && e) {
		hash_del_rcu(&e->hnode);
		if (--fbg_task_cnt == 0)
			dec_key = true;
		kfree_rcu(e, rcu);
	}
	spin_unlock_irqrestore(&fbg_task_lock, flags);

	if (inc_key)
		static_branch_enable(&fbg_has_tasks);
	else if (dec_key)
		static_branch_disable(&fbg_has_tasks);

	return count;
}

static const struct proc_ops fbg_group_tasks_fops = {
	.proc_open	= fbg_group_tasks_open,
	.proc_read	= seq_read,
	.proc_write	= fbg_group_tasks_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_frame_boost_init(void)
{
	struct proc_dir_entry *root;
	int ret;

	hrtimer_setup(&fbg_input_timer, fbg_input_timeout,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	hrtimer_setup(&fbg_scene_timer, fbg_scene_timeout,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	fbg_sysctl_hdr = register_sysctl("fbg", fbg_ctl_table);
	if (!fbg_sysctl_hdr)
		pr_err("failed to register /proc/sys/fbg sysctl\n");

	root = oplus_sched_get_root_dir();
	if (root)
		fbg_proc_dir = proc_mkdir("frame_boost", root);
	else
		fbg_proc_dir = proc_mkdir("oplus_frame_boost", NULL);
	if (fbg_proc_dir) {
		proc_create("frame_group_tasks", 0664, fbg_proc_dir, &fbg_group_tasks_fops);
		proc_create("frame_group_info", 0444, fbg_proc_dir, &fbg_group_info_fops);
	}

	oplus_sched_register_fbg_cb(fbg_get_boost_uclamp);
	oplus_sched_register_scene_cb(fbg_on_sched_assist_scene);

	ret = register_trace_android_rvh_select_task_rq_fair(fbg_select_task_rq_fair, NULL);
	if (ret)
		pr_err("select_task_rq_fair hook failed: %d\n", ret);

	return 0;
}

/* android_rvh_select_task_rq_fair is a restricted hook (permanent). */
module_init(oplus_frame_boost_init);

MODULE_DESCRIPTION("Oplus frame_boost for SM6225 (4+4) / Linux 6.18 EEVDF");
MODULE_LICENSE("GPL v2");
