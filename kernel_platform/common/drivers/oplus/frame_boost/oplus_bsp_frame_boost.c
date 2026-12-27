// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SM6225 (4+4) Oplus frame_boost for ColorOS 17 on Linux 6.18 (EEVDF).
 *
 * Adapted from OnePlusOSS SM8550 frame_boost_V1/multi_rtg interface with strict
 * dynamic 4+4 cluster detection (Cortex-A53 0-3, Cortex-A73 4-7; no prime core).
 * Coordinates cleanly with external oplus_bsp_sched_assist.ko via exported hooks.
 */
#define pr_fmt(fmt) "oplus_frame_boost: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/hashtable.h>
#include <linux/jump_label.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <linux/sysctl.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/sched.h>
#include <linux/sched/cputime.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <linux/minmax.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <trace/hooks/sched.h>
#include <soc/oplus/boot/boot_mode.h>
#include <soc/oplus/frame_boost_api.h>

#define FBG_HASH_BITS		6
#define FBG_MAX_GROUP_TASKS	64
#define FBG_MAX_GROUPS		4

/* 120 Hz = 8.33 ms, 60 Hz = 16.67 ms */
#define FBG_DEFAULT_TARGET_FPS	120

struct fbg_task_entry {
	pid_t pid;
	int group_id;
	struct hlist_node hnode;
	struct rcu_head rcu;
};

static DEFINE_HASHTABLE(fbg_task_ht, FBG_HASH_BITS);
static DEFINE_SPINLOCK(fbg_task_lock);
static unsigned int fbg_task_cnt;
static DEFINE_STATIC_KEY_FALSE(fbg_has_tasks);

static struct cpumask fbg_little_mask;
static struct cpumask fbg_big_mask;
static bool fbg_topo_ready;
static DEFINE_SPINLOCK(fbg_topo_lock);

static atomic_t fbg_sa_owns_uclamp = ATOMIC_INIT(0);
static atomic_t fbg_cur_scene = ATOMIC_INIT(0);

/* /proc/sys/fbg/* tunables (Linux 6.18 int bounds for proc_dointvec_minmax) */
static int sysctl_fbg_enabled = 1;
static int sysctl_fbg_debug;
static int sysctl_slide_boost_enabled;
static int sysctl_input_boost_enabled;
static int sysctl_input_boost_duration_ms = 600;
static int sysctl_slide_min_util = 280;
static int sysctl_target_fps = FBG_DEFAULT_TARGET_FPS;
static int sysctl_ed_task_mid_duration = 60;
static int sysctl_ed_task_max_duration = 80;
static int sysctl_ed_task_timeout_duration = 200;
static int sysctl_ed_task_mid_util = 480;
static int sysctl_ed_task_max_util = 760;
static int sysctl_sf_freq_gpu = 30;
static int sysctl_sf_migr_gpu = 30;

static int fbg_zero;
static int fbg_one = 1;
static int fbg_uclamp_max = 1024;
static int fbg_fps_min = 30;
static int fbg_fps_max = 144;
static int fbg_dur_max = 5000;
static int fbg_pct_max = 100;

static int fbg_stune_boost[FBG_MAX_GROUPS];
static DEFINE_SPINLOCK(fbg_boost_lock);

/* Boost window timer (120/60 Hz aware) */
static struct hrtimer fbg_boost_timer;
static atomic_t fbg_boost_active = ATOMIC_INIT(0);
static unsigned long fbg_boost_deadline_ns;

static struct proc_dir_entry *g_oplus_sched_root;
static DEFINE_MUTEX(g_oplus_sched_lock);
static struct proc_dir_entry *fbg_dir;
static struct ctl_table_header *fbg_ctl_hdr;

static atomic64_t fbg_stat_steered = ATOMIC64_INIT(0);
static atomic64_t fbg_stat_boosted = ATOMIC64_INIT(0);

static void fbg_ensure_topology(void)
{
	unsigned int cpu, min_freq = UINT_MAX, max_freq = 0;
	unsigned long flags;

	if (likely(READ_ONCE(fbg_topo_ready)))
		return;

	spin_lock_irqsave(&fbg_topo_lock, flags);
	if (fbg_topo_ready) {
		spin_unlock_irqrestore(&fbg_topo_lock, flags);
		return;
	}

	cpumask_clear(&fbg_little_mask);
	cpumask_clear(&fbg_big_mask);

	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

		if (!pol)
			continue;
		if (pol->cpuinfo.max_freq < min_freq)
			min_freq = pol->cpuinfo.max_freq;
		if (pol->cpuinfo.max_freq > max_freq)
			max_freq = pol->cpuinfo.max_freq;
		cpufreq_cpu_put(pol);
	}

	if (max_freq == 0 || min_freq == max_freq) {
		/* Safe SM6225 4+4 fallback: A53 (0-3) / A73 (4-7) */
		for_each_possible_cpu(cpu) {
			if (cpu < 4)
				cpumask_set_cpu(cpu, &fbg_little_mask);
			else
				cpumask_set_cpu(cpu, &fbg_big_mask);
		}
	} else {
		for_each_possible_cpu(cpu) {
			struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

			if (!pol)
				continue;
			if (pol->cpuinfo.max_freq >= max_freq)
				cpumask_set_cpu(cpu, &fbg_big_mask);
			else
				cpumask_set_cpu(cpu, &fbg_little_mask);
			cpufreq_cpu_put(pol);
		}
		if (cpumask_empty(&fbg_little_mask) || cpumask_empty(&fbg_big_mask)) {
			cpumask_clear(&fbg_little_mask);
			cpumask_clear(&fbg_big_mask);
			for_each_possible_cpu(cpu) {
				if (cpu < 4)
					cpumask_set_cpu(cpu, &fbg_little_mask);
				else
					cpumask_set_cpu(cpu, &fbg_big_mask);
			}
		}
	}

	WRITE_ONCE(fbg_topo_ready, true);
	spin_unlock_irqrestore(&fbg_topo_lock, flags);
}

const struct cpumask *oplus_fbg_get_big_mask(void)
{
	fbg_ensure_topology();
	return &fbg_big_mask;
}
EXPORT_SYMBOL_GPL(oplus_fbg_get_big_mask);

const struct cpumask *oplus_fbg_get_little_mask(void)
{
	fbg_ensure_topology();
	return &fbg_little_mask;
}
EXPORT_SYMBOL_GPL(oplus_fbg_get_little_mask);

struct proc_dir_entry *oplus_sched_get_root_dir(void)
{
	mutex_lock(&g_oplus_sched_lock);
	if (!g_oplus_sched_root)
		g_oplus_sched_root = proc_mkdir("oplus_scheduler", NULL);
	mutex_unlock(&g_oplus_sched_lock);
	return g_oplus_sched_root;
}
EXPORT_SYMBOL_GPL(oplus_sched_get_root_dir);

void oplus_fbg_set_sa_owns_uclamp(bool owned)
{
	atomic_set(&fbg_sa_owns_uclamp, owned ? 1 : 0);
}
EXPORT_SYMBOL_GPL(oplus_fbg_set_sa_owns_uclamp);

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

static enum hrtimer_restart fbg_boost_timer_fn(struct hrtimer *timer)
{
	atomic_set(&fbg_boost_active, 0);
	return HRTIMER_NORESTART;
}

static void fbg_arm_boost_window(unsigned int dur_ms)
{
	u64 now = ktime_get_ns();
	u64 end = now + (u64)dur_ms * NSEC_PER_MSEC;

	atomic_set(&fbg_boost_active, 1);
	if (end > READ_ONCE(fbg_boost_deadline_ns)) {
		WRITE_ONCE(fbg_boost_deadline_ns, end);
		hrtimer_start(&fbg_boost_timer, ms_to_ktime(dur_ms),
			      HRTIMER_MODE_REL);
	}
}

void oplus_fbg_notify_scene(unsigned int scene)
{
	atomic_set(&fbg_cur_scene, (int)scene);
	if (!READ_ONCE(sysctl_fbg_enabled))
		return;
	if (scene) {
		unsigned int dur = clamp(READ_ONCE(sysctl_input_boost_duration_ms),
					 50, 2000);
		fbg_arm_boost_window(dur);
	} else {
		atomic_set(&fbg_boost_active, 0);
	}
}
EXPORT_SYMBOL_GPL(oplus_fbg_notify_scene);

int fbg_set_stune_boost(int value, int group_id, int type)
{
	unsigned long flags;

	if (group_id < 0 || group_id >= FBG_MAX_GROUPS)
		return -EINVAL;
	spin_lock_irqsave(&fbg_boost_lock, flags);
	fbg_stune_boost[group_id] = clamp(value, 0, 100);
	spin_unlock_irqrestore(&fbg_boost_lock, flags);
	if (value > 0)
		fbg_arm_boost_window(clamp(READ_ONCE(sysctl_input_boost_duration_ms),
					   50, 2000));
	return 0;
}
EXPORT_SYMBOL_GPL(fbg_set_stune_boost);

int fbg_get_stune_boost(int group_id, int type)
{
	if (group_id < 0 || group_id >= FBG_MAX_GROUPS)
		return 0;
	return READ_ONCE(fbg_stune_boost[group_id]);
}
EXPORT_SYMBOL_GPL(fbg_get_stune_boost);

bool fbg_is_frame_task(struct task_struct *task)
{
	bool found;

	if (!task || !static_branch_unlikely(&fbg_has_tasks))
		return false;

	rcu_read_lock();
	found = (fbg_find_rcu(task->pid) != NULL);
	rcu_read_unlock();
	return found;
}
EXPORT_SYMBOL_GPL(fbg_is_frame_task);

static inline unsigned int fbg_frame_budget_us(void)
{
	int fps = READ_ONCE(sysctl_target_fps);

	if (fps >= 115)
		return 8333;
	if (fps >= 85)
		return 11111;
	return 16667;
}

unsigned int fbg_get_boost_uclamp(struct task_struct *task)
{
	struct fbg_task_entry *e;
	unsigned int uclamp = 0;
	unsigned int budget_us, mid_us, max_us;
	u64 run_ns = 0;
	int scene;
	bool active;

	if (!task || !READ_ONCE(sysctl_fbg_enabled))
		return 0;
	if (!static_branch_unlikely(&fbg_has_tasks))
		return 0;

	rcu_read_lock();
	e = fbg_find_rcu(task->pid);
	if (e) {
		int boost_pct = READ_ONCE(fbg_stune_boost[e->group_id]);

		uclamp = READ_ONCE(sysctl_slide_min_util);
		if (boost_pct > 0)
			uclamp = max(uclamp, (unsigned int)(boost_pct * 1024 / 100));
	}
	rcu_read_unlock();

	if (!e)
		return 0;

	scene = atomic_read(&fbg_cur_scene);
	active = atomic_read(&fbg_boost_active) != 0;

	if (READ_ONCE(sysctl_slide_boost_enabled) ||
	    READ_ONCE(sysctl_input_boost_enabled) ||
	    scene || active) {
		budget_us = fbg_frame_budget_us();
		mid_us = budget_us * READ_ONCE(sysctl_ed_task_mid_duration) / 100;
		max_us = budget_us * READ_ONCE(sysctl_ed_task_max_duration) / 100;

		/* Use accumulated task runtime ratio safely without rq->lock */
		run_ns = task->se.sum_exec_runtime;
		if (run_ns && max_us > 0) {
			unsigned int slice_us = (unsigned int)do_div(run_ns, (u32)(budget_us * NSEC_PER_USEC)) / NSEC_PER_USEC;

			if (slice_us >= max_us)
				uclamp = max(uclamp, (unsigned int)READ_ONCE(sysctl_ed_task_max_util));
			else if (slice_us >= mid_us)
				uclamp = max(uclamp, (unsigned int)READ_ONCE(sysctl_ed_task_mid_util));
		}
		atomic64_inc(&fbg_stat_boosted);
	}

	return min(uclamp, 1024U);
}
EXPORT_SYMBOL_GPL(fbg_get_boost_uclamp);

static inline unsigned int fbg_uclamp_bucket_id(unsigned int val)
{
#ifdef UCLAMP_BUCKETS
	unsigned int delta = DIV_ROUND_CLOSEST(SCHED_CAPACITY_SCALE, UCLAMP_BUCKETS);

	return min_t(unsigned int, val / delta, UCLAMP_BUCKETS - 1);
#else
	return min_t(unsigned int, val / 51U, 19U);
#endif
}

static void fbg_uclamp_eff_get(void *unused, struct task_struct *p,
			       enum uclamp_id clamp_id,
			       struct uclamp_se *uc_max,
			       struct uclamp_se *uc_eff, int *ret)
{
	unsigned int target, val;

	if (likely(clamp_id != UCLAMP_MIN) || !p || !uc_max || !uc_eff || !ret)
		return;
	if (atomic_read(&fbg_sa_owns_uclamp))
		return;
	if (!READ_ONCE(sysctl_fbg_enabled) || !static_branch_unlikely(&fbg_has_tasks))
		return;

	target = fbg_get_boost_uclamp(p);
	if (!target)
		return;

	val = min_t(unsigned int, target, uc_max->value);
	/* uc_eff is uninitialized on the caller's stack in kernel/sched/core.c */
	if (p->uclamp_req[UCLAMP_MIN].value >= val)
		return;

	memset(uc_eff, 0, sizeof(*uc_eff));
	uc_eff->value = val;
	uc_eff->bucket_id = fbg_uclamp_bucket_id(val);
	uc_eff->user_defined = 1;
	*ret = 1;
}

static void fbg_select_task_rq_fair(void *unused, struct task_struct *p,
				    int prev_cpu, int sd_flag, int wake_flags,
				    int *target_cpu)
{
	const struct cpumask *big;
	int cpu;

	if (!READ_ONCE(sysctl_fbg_enabled) || !static_branch_unlikely(&fbg_has_tasks))
		return;
	if (!target_cpu || !fbg_is_frame_task(p))
		return;

	big = oplus_fbg_get_big_mask();
	if (cpumask_empty(big))
		return;

	/* Preserve cache locality when already on A73 (big cluster) */
	if (prev_cpu >= 0 && prev_cpu < nr_cpu_ids &&
	    cpumask_test_cpu(prev_cpu, big) &&
	    cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
	    cpu_online(prev_cpu)) {
		*target_cpu = prev_cpu;
		return;
	}

	/* Prefer an idle A73 core for wakeup latency under 120 Hz */
	for_each_cpu_and(cpu, big, p->cpus_ptr) {
		if (cpu_online(cpu) && available_idle_cpu(cpu)) {
			*target_cpu = cpu;
			atomic64_inc(&fbg_stat_steered);
			return;
		}
	}
}

static ssize_t frame_group_tasks_write(struct file *file, const char __user *buf,
				       size_t count, loff_t *ppos)
{
	char kbuf[64];
	pid_t pid = 0;
	int add = 0, grp = 0, n;
	struct fbg_task_entry *e;
	unsigned long flags;
	bool was_empty, now_empty;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	n = sscanf(kbuf, "%d %d %d", &pid, &add, &grp);
	if (n < 2 || pid <= 0)
		return -EINVAL;
	grp = clamp(grp, 0, FBG_MAX_GROUPS - 1);

	spin_lock_irqsave(&fbg_task_lock, flags);
	was_empty = (fbg_task_cnt == 0);
	e = fbg_find_locked(pid);
	if (add) {
		if (e) {
			e->group_id = grp;
		} else if (fbg_task_cnt < FBG_MAX_GROUP_TASKS) {
			e = kmalloc(sizeof(*e), GFP_ATOMIC);
			if (e) {
				e->pid = pid;
				e->group_id = grp;
				hash_add_rcu(fbg_task_ht, &e->hnode, pid);
				fbg_task_cnt++;
			}
		}
	} else if (e) {
		hash_del_rcu(&e->hnode);
		fbg_task_cnt--;
		kfree_rcu(e, rcu);
	}
	now_empty = (fbg_task_cnt == 0);
	spin_unlock_irqrestore(&fbg_task_lock, flags);

	if (was_empty && !now_empty)
		static_branch_enable(&fbg_has_tasks);
	else if (!was_empty && now_empty)
		static_branch_disable(&fbg_has_tasks);

	return count;
}

static int frame_group_tasks_show(struct seq_file *m, void *v)
{
	struct fbg_task_entry *e;
	int bkt;

	rcu_read_lock();
	hash_for_each_rcu(fbg_task_ht, bkt, e, hnode)
		seq_printf(m, "%d %d\n", e->pid, e->group_id);
	rcu_read_unlock();
	return 0;
}

static int frame_group_tasks_open(struct inode *inode, struct file *file)
{
	return single_open(file, frame_group_tasks_show, NULL);
}

static const struct proc_ops fbg_tasks_ops = {
	.proc_open	= frame_group_tasks_open,
	.proc_read	= seq_read,
	.proc_write	= frame_group_tasks_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int frame_group_info_show(struct seq_file *m, void *v)
{
	fbg_ensure_topology();
	seq_printf(m,
		   "enabled=%d target_fps=%d budget_us=%u scene=%#x boost_active=%d\n"
		   "little_mask=%*pbl big_mask=%*pbl\n"
		   "tasks=%u sa_owns_uclamp=%d steered=%lld boosted=%lld\n"
		   "slide_min_util=%d ed_mid_util=%d ed_max_util=%d\n",
		   READ_ONCE(sysctl_fbg_enabled),
		   READ_ONCE(sysctl_target_fps),
		   fbg_frame_budget_us(),
		   atomic_read(&fbg_cur_scene),
		   atomic_read(&fbg_boost_active),
		   cpumask_pr_args(&fbg_little_mask),
		   cpumask_pr_args(&fbg_big_mask),
		   READ_ONCE(fbg_task_cnt),
		   atomic_read(&fbg_sa_owns_uclamp),
		   (long long)atomic64_read(&fbg_stat_steered),
		   (long long)atomic64_read(&fbg_stat_boosted),
		   READ_ONCE(sysctl_slide_min_util),
		   READ_ONCE(sysctl_ed_task_mid_util),
		   READ_ONCE(sysctl_ed_task_max_util));
	return 0;
}

static int frame_group_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, frame_group_info_show, NULL);
}

static const struct proc_ops fbg_info_ops = {
	.proc_open	= frame_group_info_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static const struct ctl_table fbg_ctl_table[] = {
	{
		.procname	= "frame_boost_enabled",
		.data		= &sysctl_fbg_enabled,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_one,
	},
	{
		.procname	= "frame_boost_debug",
		.data		= &sysctl_fbg_debug,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_one,
	},
	{
		.procname	= "slide_boost_enabled",
		.data		= &sysctl_slide_boost_enabled,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_one,
	},
	{
		.procname	= "input_boost_enabled",
		.data		= &sysctl_input_boost_enabled,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_one,
	},
	{
		.procname	= "input_boost_duration_ms",
		.data		= &sysctl_input_boost_duration_ms,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_dur_max,
	},
	{
		.procname	= "slide_min_util",
		.data		= &sysctl_slide_min_util,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_uclamp_max,
	},
	{
		.procname	= "target_fps",
		.data		= &sysctl_target_fps,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_fps_min,
		.extra2		= &fbg_fps_max,
	},
	{
		.procname	= "ed_task_mid_duration",
		.data		= &sysctl_ed_task_mid_duration,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_pct_max,
	},
	{
		.procname	= "ed_task_max_duration",
		.data		= &sysctl_ed_task_max_duration,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_pct_max,
	},
	{
		.procname	= "ed_task_timeout_duration",
		.data		= &sysctl_ed_task_timeout_duration,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_dur_max,
	},
	{
		.procname	= "ed_task_mid_util",
		.data		= &sysctl_ed_task_mid_util,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_uclamp_max,
	},
	{
		.procname	= "ed_task_max_util",
		.data		= &sysctl_ed_task_max_util,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_uclamp_max,
	},
	{
		.procname	= "sf_freq_gpu",
		.data		= &sysctl_sf_freq_gpu,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_pct_max,
	},
	{
		.procname	= "sf_migr_gpu",
		.data		= &sysctl_sf_migr_gpu,
		.maxlen		= sizeof(int),
		.mode		= 0664,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &fbg_zero,
		.extra2		= &fbg_pct_max,
	},
};

static int __init oplus_frame_boost_init(void)
{
	struct proc_dir_entry *root;
	int ret;

	hash_init(fbg_task_ht);
	hrtimer_setup(&fbg_boost_timer, fbg_boost_timer_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	root = oplus_sched_get_root_dir();
	if (root) {
		fbg_dir = proc_mkdir("frame_boost", root);
		if (fbg_dir) {
			proc_create("frame_group_tasks", 0664, fbg_dir, &fbg_tasks_ops);
			proc_create("frame_group_info", 0444, fbg_dir, &fbg_info_ops);
		}
	}

	fbg_ctl_hdr = register_sysctl("fbg", fbg_ctl_table);
	if (!fbg_ctl_hdr)
		pr_err("failed to register /proc/sys/fbg sysctl table\n");

	if (oplus_is_recovery_mode())
		return 0;

	ret = register_trace_android_rvh_select_task_rq_fair(fbg_select_task_rq_fair, NULL);
	if (ret)
		pr_err("select_task_rq_fair hook failed: %d\n", ret);

	ret = register_trace_android_rvh_uclamp_eff_get(fbg_uclamp_eff_get, NULL);
	if (ret)
		pr_err("uclamp_eff_get hook failed: %d\n", ret);

	return 0;
}
late_initcall(oplus_frame_boost_init);

MODULE_DESCRIPTION("Oplus frame_boost built-in for SM6225 (4+4) / Linux 6.18 EEVDF");
MODULE_LICENSE("GPL v2");
