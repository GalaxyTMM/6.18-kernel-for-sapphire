// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM6225 (4+4) sched_assist UX/VIP helper for ColorOS 17 on Linux 6.18 GKI.
 *
 * Uses dynamic cpufreq capacity detection (no 1+4+3 / prime-core hardcoding)
 * and a spinlock-protected hashtable instead of mutating EEVDF sched_entity.
 */
#define pr_fmt(fmt) "oplus_sched_assist: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/hashtable.h>
#include <linux/spinlock.h>
#include <linux/cpufreq.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <trace/hooks/sched.h>
#include "sa_common.h"

#define SA_HASH_BITS	8
#define SA_MAX_FG_UIDS	16

struct sa_task_entry {
	pid_t pid;
	bool ux;
	unsigned long im_flag;
	struct hlist_node hnode;
};

static DEFINE_HASHTABLE(sa_task_ht, SA_HASH_BITS);
static DEFINE_SPINLOCK(sa_task_lock);
static atomic_t sa_task_cnt = ATOMIC_INIT(0);

static uid_t fg_uids[SA_MAX_FG_UIDS];
static unsigned int fg_uid_cnt;
static DEFINE_SPINLOCK(fg_uid_lock);

static int g_sa_enabled = 1;
static unsigned int g_ux_min_uclamp = 128; /* Gentle EAS-friendly boost (0..1024) */
static struct cpumask sa_little_mask;
static struct cpumask sa_big_mask;

static struct proc_dir_entry *sa_sched_root;
static struct proc_dir_entry *sa_dir;

static void sa_init_cpu_topology(void)
{
	unsigned int cpu;
	unsigned int min_freq = UINT_MAX, max_freq = 0;

	cpumask_clear(&sa_little_mask);
	cpumask_clear(&sa_big_mask);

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
		/* Safe SM6225 4+4 fallback */
		for_each_possible_cpu(cpu) {
			if (cpu < 4)
				cpumask_set_cpu(cpu, &sa_little_mask);
			else
				cpumask_set_cpu(cpu, &sa_big_mask);
		}
		return;
	}

	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

		if (!pol)
			continue;
		if (pol->cpuinfo.max_freq >= max_freq)
			cpumask_set_cpu(cpu, &sa_big_mask);
		else
			cpumask_set_cpu(cpu, &sa_little_mask);
		cpufreq_cpu_put(pol);
	}
}

const struct cpumask *oplus_sched_get_big_mask(void)
{
	return &sa_big_mask;
}
EXPORT_SYMBOL_GPL(oplus_sched_get_big_mask);

const struct cpumask *oplus_sched_get_little_mask(void)
{
	return &sa_little_mask;
}
EXPORT_SYMBOL_GPL(oplus_sched_get_little_mask);

static struct sa_task_entry *sa_find_locked(pid_t pid)
{
	struct sa_task_entry *e;

	hash_for_each_possible(sa_task_ht, e, hnode, pid) {
		if (e->pid == pid)
			return e;
	}
	return NULL;
}

static bool sa_comm_is_ux_default(const struct task_struct *task)
{
	if (!task)
		return false;
	if (unlikely(!strncmp(task->comm, "surfaceflinger", 14) ||
		     !strncmp(task->comm, "RenderThread", 12) ||
		     !strncmp(task->comm, "hwuiTask", 8) ||
		     !strncmp(task->comm, "composer", 8)))
		return true;
	return false;
}

bool test_task_ux(struct task_struct *task)
{
	unsigned long flags;
	struct sa_task_entry *e;
	bool ux = false;

	if (unlikely(!g_sa_enabled || !task))
		return false;

	if (sa_comm_is_ux_default(task))
		return true;

	/* Fast path: avoid scheduler hot-path spinlock when no custom tasks exist. */
	if (likely(!atomic_read(&sa_task_cnt)))
		return false;

	spin_lock_irqsave(&sa_task_lock, flags);
	e = sa_find_locked(task->pid);
	if (e)
		ux = e->ux;
	spin_unlock_irqrestore(&sa_task_lock, flags);
	return ux;
}
EXPORT_SYMBOL_GPL(test_task_ux);

unsigned long oplus_get_im_flag(struct task_struct *task)
{
	unsigned long flags;
	unsigned long im = 0;
	struct sa_task_entry *e;

	if (!task)
		return 0;

	if (!strncmp(task->comm, "surfaceflinger", 14))
		im |= BIT(IM_FLAG_SURFACEFLINGER);
	else if (!strncmp(task->comm, "system_server", 13))
		im |= BIT(IM_FLAG_SYSTEMSERVER_PID);

	if (likely(!atomic_read(&sa_task_cnt)))
		return im;

	spin_lock_irqsave(&sa_task_lock, flags);
	e = sa_find_locked(task->pid);
	if (e)
		im |= e->im_flag;
	spin_unlock_irqrestore(&sa_task_lock, flags);
	return im;
}
EXPORT_SYMBOL_GPL(oplus_get_im_flag);

void oplus_set_im_flag(struct task_struct *task, int bit, bool set)
{
	unsigned long flags;
	struct sa_task_entry *e;

	if (!task || bit < 0 || bit >= BITS_PER_LONG)
		return;

	spin_lock_irqsave(&sa_task_lock, flags);
	e = sa_find_locked(task->pid);
	if (!e && set) {
		e = kzalloc(sizeof(*e), GFP_ATOMIC);
		if (e) {
			e->pid = task->pid;
			hash_add(sa_task_ht, &e->hnode, e->pid);
			atomic_inc(&sa_task_cnt);
		}
	}
	if (e) {
		if (set)
			set_bit(bit, &e->im_flag);
		else
			clear_bit(bit, &e->im_flag);
		if (!e->ux && !e->im_flag) {
			hash_del(&e->hnode);
			atomic_dec(&sa_task_cnt);
			kfree(e);
		}
	}
	spin_unlock_irqrestore(&sa_task_lock, flags);
}
EXPORT_SYMBOL_GPL(oplus_set_im_flag);

void oplus_set_task_ux(struct task_struct *task, bool is_ux)
{
	unsigned long flags;
	struct sa_task_entry *e;

	if (!task)
		return;

	spin_lock_irqsave(&sa_task_lock, flags);
	e = sa_find_locked(task->pid);
	if (!e && is_ux) {
		e = kzalloc(sizeof(*e), GFP_ATOMIC);
		if (e) {
			e->pid = task->pid;
			hash_add(sa_task_ht, &e->hnode, e->pid);
			atomic_inc(&sa_task_cnt);
		}
	}
	if (e) {
		e->ux = is_ux;
		if (!e->ux && !e->im_flag) {
			hash_del(&e->hnode);
			atomic_dec(&sa_task_cnt);
			kfree(e);
		}
	}
	spin_unlock_irqrestore(&sa_task_lock, flags);
}
EXPORT_SYMBOL_GPL(oplus_set_task_ux);

bool is_fg(uid_t uid)
{
	unsigned long flags;
	unsigned int i;
	bool found = false;

	spin_lock_irqsave(&fg_uid_lock, flags);
	for (i = 0; i < fg_uid_cnt; i++) {
		if (fg_uids[i] == uid) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&fg_uid_lock, flags);
	return found;
}
EXPORT_SYMBOL_GPL(is_fg);

#define SA_UCLAMP_BUCKET_DELTA	DIV_ROUND_CLOSEST(SCHED_CAPACITY_SCALE, UCLAMP_BUCKETS)

static inline unsigned int sa_uclamp_bucket_id(unsigned int clamp_value)
{
	return min_t(unsigned int, clamp_value / SA_UCLAMP_BUCKET_DELTA,
		     UCLAMP_BUCKETS - 1);
}

static void sa_uclamp_eff_get(void *data, struct task_struct *p,
			      enum uclamp_id clamp_id,
			      struct uclamp_se *uclamp_max,
			      struct uclamp_se *uclamp_eff, int *ret)
{
	unsigned int val;

	if (!g_sa_enabled || !p || !uclamp_max || !uclamp_eff || !ret)
		return;
	if (clamp_id != UCLAMP_MIN || !g_ux_min_uclamp)
		return;
	if (!test_task_ux(p))
		return;

	val = min_t(unsigned int, g_ux_min_uclamp, uclamp_max->value);
	/* uc_eff is uninitialized on the caller's stack in kernel/sched/core.c:1778! */
	if (p->uclamp_req[UCLAMP_MIN].value >= val)
		return;

	memset(uclamp_eff, 0, sizeof(*uclamp_eff));
	uclamp_eff->value = val;
	uclamp_eff->bucket_id = sa_uclamp_bucket_id(val);
	uclamp_eff->user_defined = 1;
	*ret = 1;
}

static int sa_enabled_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", g_sa_enabled);
	return 0;
}

static int sa_enabled_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_enabled_show, NULL);
}

static ssize_t sa_enabled_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	int val;

	if (kstrtoint_from_user(buf, count, 10, &val))
		return -EINVAL;
	g_sa_enabled = val ? 1 : 0;
	return count;
}

static const struct proc_ops sa_enabled_fops = {
	.proc_open	= sa_enabled_open,
	.proc_read	= seq_read,
	.proc_write	= sa_enabled_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_uclamp_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", g_ux_min_uclamp);
	return 0;
}

static int sa_uclamp_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_uclamp_show, NULL);
}

static ssize_t sa_uclamp_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	unsigned int val;

	if (kstrtouint_from_user(buf, count, 10, &val) || val > SCHED_CAPACITY_SCALE)
		return -EINVAL;
	g_ux_min_uclamp = val;
	return count;
}

static const struct proc_ops sa_uclamp_fops = {
	.proc_open	= sa_uclamp_open,
	.proc_read	= seq_read,
	.proc_write	= sa_uclamp_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_fg_uid_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&fg_uid_lock, flags);
	for (i = 0; i < fg_uid_cnt; i++)
		seq_printf(m, "%u\n", fg_uids[i]);
	spin_unlock_irqrestore(&fg_uid_lock, flags);
	return 0;
}

static int sa_fg_uid_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_fg_uid_show, NULL);
}

static ssize_t sa_fg_uid_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	char kbuf[128];
	char *p, *tok;
	unsigned long flags;
	uid_t uid;
	unsigned int n = 0;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	spin_lock_irqsave(&fg_uid_lock, flags);
	p = kbuf;
	while ((tok = strsep(&p, " \t\n,")) != NULL && n < SA_MAX_FG_UIDS) {
		if (!*tok)
			continue;
		if (!kstrtou32(tok, 10, &uid))
			fg_uids[n++] = uid;
	}
	fg_uid_cnt = n;
	spin_unlock_irqrestore(&fg_uid_lock, flags);
	return count;
}

static const struct proc_ops sa_fg_uid_fops = {
	.proc_open	= sa_fg_uid_open,
	.proc_read	= seq_read,
	.proc_write	= sa_fg_uid_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_ux_task_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	struct sa_task_entry *e;
	int bkt;

	spin_lock_irqsave(&sa_task_lock, flags);
	hash_for_each(sa_task_ht, bkt, e, hnode) {
		seq_printf(m, "pid=%d ux=%d im=%#lx\n", e->pid, e->ux, e->im_flag);
	}
	spin_unlock_irqrestore(&sa_task_lock, flags);
	return 0;
}

static int sa_ux_task_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_ux_task_show, NULL);
}

static ssize_t sa_ux_task_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	char kbuf[64];
	pid_t pid;
	int val;
	struct task_struct *task;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	if (sscanf(kbuf, "%d %d", &pid, &val) != 2 || pid <= 0)
		return -EINVAL;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	if (!task)
		return -ESRCH;

	oplus_set_task_ux(task, val != 0);
	put_task_struct(task);
	return count;
}

static const struct proc_ops sa_ux_task_fops = {
	.proc_open	= sa_ux_task_open,
	.proc_read	= seq_read,
	.proc_write	= sa_ux_task_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_debug_show(struct seq_file *m, void *v)
{
	seq_printf(m, "enabled=%d ux_min_uclamp=%u little=%*pbl big=%*pbl fg_cnt=%u\n",
		   g_sa_enabled, g_ux_min_uclamp,
		   cpumask_pr_args(&sa_little_mask),
		   cpumask_pr_args(&sa_big_mask),
		   fg_uid_cnt);
	return 0;
}

static int sa_debug_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_debug_show, NULL);
}

static const struct proc_ops sa_debug_fops = {
	.proc_open	= sa_debug_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_sched_assist_init(void)
{
	int ret;

	sa_init_cpu_topology();

	sa_sched_root = proc_mkdir("oplus_scheduler", NULL);
	if (sa_sched_root)
		sa_dir = proc_mkdir("sched_assist", sa_sched_root);
	if (sa_dir) {
		proc_create("sched_assist_enabled", 0664, sa_dir, &sa_enabled_fops);
		proc_create("ux_min_uclamp", 0664, sa_dir, &sa_uclamp_fops);
		proc_create("fg_uid", 0664, sa_dir, &sa_fg_uid_fops);
		proc_create("ux_task", 0664, sa_dir, &sa_ux_task_fops);
		proc_create("debug_info", 0444, sa_dir, &sa_debug_fops);
	}

	ret = register_trace_android_rvh_uclamp_eff_get(sa_uclamp_eff_get, NULL);
	if (ret)
		pr_warn("uclamp_eff_get hook unavailable: %d\n", ret);

	pr_info("init done (little=%*pbl big=%*pbl uclamp_min=%u)\n",
		cpumask_pr_args(&sa_little_mask),
		cpumask_pr_args(&sa_big_mask),
		g_ux_min_uclamp);
	return 0;
}

/* android_rvh_uclamp_eff_get is a restricted hook (cannot be unregistered). */
module_init(oplus_sched_assist_init);

MODULE_DESCRIPTION("Oplus sched_assist UX/VIP helper for SM6225 (4+4) Linux 6.18");
MODULE_LICENSE("GPL v2");
