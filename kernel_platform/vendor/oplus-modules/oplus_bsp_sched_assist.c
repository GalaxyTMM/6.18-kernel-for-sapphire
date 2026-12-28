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
#include <linux/jump_label.h>
#include <linux/rcupdate.h>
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
	struct rcu_head rcu;
};

static DEFINE_HASHTABLE(sa_task_ht, SA_HASH_BITS);
static DEFINE_SPINLOCK(sa_task_lock);
static unsigned int sa_task_cnt;
static DEFINE_STATIC_KEY_FALSE(sa_has_custom_tasks);

static uid_t fg_uids[SA_MAX_FG_UIDS];
static unsigned int fg_uid_cnt;
static DEFINE_SPINLOCK(fg_uid_lock);

static int g_sa_enabled = 1;
static unsigned int g_ux_min_uclamp = 160; /* 120 Hz UI/RenderThread floor (0..1024) */
static unsigned int g_ux_sf_uclamp = 256;  /* 120 Hz compositor floor (SF/composer/RenderEngine) */
static unsigned int g_sa_scene;
static oplus_fbg_uclamp_cb_t g_fbg_uclamp_cb;
static oplus_sa_scene_cb_t g_sa_scene_cb;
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

void oplus_sched_register_fbg_cb(oplus_fbg_uclamp_cb_t cb)
{
	WRITE_ONCE(g_fbg_uclamp_cb, cb);
}
EXPORT_SYMBOL_GPL(oplus_sched_register_fbg_cb);

void oplus_sched_register_scene_cb(oplus_sa_scene_cb_t cb)
{
	WRITE_ONCE(g_sa_scene_cb, cb);
}
EXPORT_SYMBOL_GPL(oplus_sched_register_scene_cb);

unsigned int oplus_sched_get_scene(void)
{
	return READ_ONCE(g_sa_scene);
}
EXPORT_SYMBOL_GPL(oplus_sched_get_scene);

static struct sa_task_entry *sa_find_locked(pid_t pid)
{
	struct sa_task_entry *e;

	hash_for_each_possible(sa_task_ht, e, hnode, pid) {
		if (e->pid == pid)
			return e;
	}
	return NULL;
}

static inline struct sa_task_entry *sa_find_rcu(pid_t pid)
{
	struct sa_task_entry *e;

	hash_for_each_possible_rcu(sa_task_ht, e, hnode, pid) {
		if (e->pid == pid)
			return e;
	}
	return NULL;
}

static inline bool sa_comm_is_compositor(const struct task_struct *task)
{
	const char *c = task->comm;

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

static inline bool sa_comm_is_ux_default(const struct task_struct *task)
{
	const char *c = task->comm;

	switch (c[0]) {
	case 's':
		return !strncmp(c, "surfaceflinger", 14);
	case 'R':
		return !strncmp(c, "RenderThread", 12) ||
		       !strncmp(c, "RenderEngine", 12);
	case 'h':
		return !strncmp(c, "hwuiTask", 8);
	case 'c':
		return !strncmp(c, "composer", 8);
	default:
		return false;
	}
}

bool test_task_ux(struct task_struct *task)
{
	struct sa_task_entry *e;
	bool ux = false;

	if (unlikely(!READ_ONCE(g_sa_enabled) || !task))
		return false;

	if (sa_comm_is_ux_default(task))
		return true;

	/* Zero-overhead fast path when no custom UX/IM tasks are registered. */
	if (likely(!static_branch_unlikely(&sa_has_custom_tasks)))
		return false;

	rcu_read_lock();
	e = sa_find_rcu(task->pid);
	if (e)
		ux = READ_ONCE(e->ux);
	rcu_read_unlock();
	return ux;
}
EXPORT_SYMBOL_GPL(test_task_ux);

unsigned long oplus_get_im_flag(struct task_struct *task)
{
	unsigned long im = 0;
	struct sa_task_entry *e;

	if (unlikely(!task))
		return 0;

	if (task->comm[0] == 's') {
		if (!strncmp(task->comm, "surfaceflinger", 14))
			im |= BIT(IM_FLAG_SURFACEFLINGER);
		else if (!strncmp(task->comm, "system_server", 13))
			im |= BIT(IM_FLAG_SYSTEMSERVER_PID);
	}

	if (likely(!static_branch_unlikely(&sa_has_custom_tasks)))
		return im;

	rcu_read_lock();
	e = sa_find_rcu(task->pid);
	if (e)
		im |= READ_ONCE(e->im_flag);
	rcu_read_unlock();
	return im;
}
EXPORT_SYMBOL_GPL(oplus_get_im_flag);

void oplus_set_im_flag(struct task_struct *task, int bit, bool set)
{
	unsigned long flags;
	struct sa_task_entry *e;
	bool inc_key = false, dec_key = false;

	if (!task || bit < 0 || bit >= BITS_PER_LONG)
		return;

	spin_lock_irqsave(&sa_task_lock, flags);
	e = sa_find_locked(task->pid);
	if (!e && set) {
		e = kzalloc(sizeof(*e), GFP_ATOMIC);
		if (e) {
			e->pid = task->pid;
			hash_add_rcu(sa_task_ht, &e->hnode, e->pid);
			if (++sa_task_cnt == 1)
				inc_key = true;
		}
	}
	if (e) {
		if (set)
			set_bit(bit, &e->im_flag);
		else
			clear_bit(bit, &e->im_flag);
		if (!e->ux && !e->im_flag) {
			hash_del_rcu(&e->hnode);
			if (--sa_task_cnt == 0)
				dec_key = true;
			kfree_rcu(e, rcu);
		}
	}
	spin_unlock_irqrestore(&sa_task_lock, flags);

	if (inc_key)
		static_branch_enable(&sa_has_custom_tasks);
	else if (dec_key)
		static_branch_disable(&sa_has_custom_tasks);
}
EXPORT_SYMBOL_GPL(oplus_set_im_flag);

void oplus_set_task_ux(struct task_struct *task, bool is_ux)
{
	unsigned long flags;
	struct sa_task_entry *e;
	bool inc_key = false, dec_key = false;

	if (!task)
		return;

	spin_lock_irqsave(&sa_task_lock, flags);
	e = sa_find_locked(task->pid);
	if (!e && is_ux) {
		e = kzalloc(sizeof(*e), GFP_ATOMIC);
		if (e) {
			e->pid = task->pid;
			hash_add_rcu(sa_task_ht, &e->hnode, e->pid);
			if (++sa_task_cnt == 1)
				inc_key = true;
		}
	}
	if (e) {
		WRITE_ONCE(e->ux, is_ux);
		if (!e->ux && !e->im_flag) {
			hash_del_rcu(&e->hnode);
			if (--sa_task_cnt == 0)
				dec_key = true;
			kfree_rcu(e, rcu);
		}
	}
	spin_unlock_irqrestore(&sa_task_lock, flags);

	if (inc_key)
		static_branch_enable(&sa_has_custom_tasks);
	else if (dec_key)
		static_branch_disable(&sa_has_custom_tasks);
}
EXPORT_SYMBOL_GPL(oplus_set_task_ux);

bool is_fg(uid_t uid)
{
	unsigned long flags;
	unsigned int i, cnt;
	bool found = false;

	if (oplus_is_fg_uid(uid))
		return true;

	if (likely(!READ_ONCE(fg_uid_cnt)))
		return false;

	spin_lock_irqsave(&fg_uid_lock, flags);
	cnt = fg_uid_cnt;
	for (i = 0; i < cnt; i++) {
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
	oplus_fbg_uclamp_cb_t fbg_cb;
	unsigned int target = 0, fbg_min = 0, val;

	if (likely(clamp_id != UCLAMP_MIN))
		return;
	if (unlikely(!READ_ONCE(g_sa_enabled) || !p || !uclamp_max || !uclamp_eff || !ret))
		return;

	if (sa_comm_is_compositor(p))
		target = max_t(unsigned int, READ_ONCE(g_ux_min_uclamp),
			       READ_ONCE(g_ux_sf_uclamp));
	else if (test_task_ux(p))
		target = READ_ONCE(g_ux_min_uclamp);

	fbg_min = fbg_get_boost_uclamp(p);
	fbg_cb = READ_ONCE(g_fbg_uclamp_cb);
	if (fbg_cb)
		fbg_min = max(fbg_min, fbg_cb(p));

	if (fbg_min > target)
		target = fbg_min;
	if (unlikely(!target))
		return;

	val = min_t(unsigned int, target, uclamp_max->value);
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

static int sa_sf_uclamp_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", READ_ONCE(g_ux_sf_uclamp));
	return 0;
}

static int sa_sf_uclamp_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_sf_uclamp_show, NULL);
}

static ssize_t sa_sf_uclamp_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	unsigned int val;

	if (kstrtouint_from_user(buf, count, 10, &val) || val > SCHED_CAPACITY_SCALE)
		return -EINVAL;
	WRITE_ONCE(g_ux_sf_uclamp, val);
	return count;
}

static const struct proc_ops sa_sf_uclamp_fops = {
	.proc_open	= sa_sf_uclamp_open,
	.proc_read	= seq_read,
	.proc_write	= sa_sf_uclamp_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_scene_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", READ_ONCE(g_sa_scene));
	return 0;
}

static int sa_scene_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_scene_show, NULL);
}

static ssize_t sa_scene_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *ppos)
{
	unsigned int val;
	oplus_sa_scene_cb_t cb;

	if (kstrtouint_from_user(buf, count, 0, &val))
		return -EINVAL;
	WRITE_ONCE(g_sa_scene, val);
	oplus_fbg_notify_scene(val);
	cb = READ_ONCE(g_sa_scene_cb);
	if (cb)
		cb(val);
	return count;
}

static const struct proc_ops sa_scene_fops = {
	.proc_open	= sa_scene_open,
	.proc_read	= seq_read,
	.proc_write	= sa_scene_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_debug_show(struct seq_file *m, void *v)
{
	seq_printf(m, "enabled=%d scene=%#x ux_min_uclamp=%u sf_uclamp=%u little=%*pbl big=%*pbl fg_cnt=%u\n",
		   READ_ONCE(g_sa_enabled), READ_ONCE(g_sa_scene),
		   READ_ONCE(g_ux_min_uclamp), READ_ONCE(g_ux_sf_uclamp),
		   cpumask_pr_args(&sa_little_mask),
		   cpumask_pr_args(&sa_big_mask),
		   READ_ONCE(fg_uid_cnt));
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

/* Additional nodes matching live sapphire /proc/oplus_scheduler/sched_assist/ */
static int g_sa_debug_enabled;
static int g_sa_tpd_id;

static int sa_debug_enabled_show(struct seq_file *m, void *v)
{
	seq_printf(m, "debug_enabled=%d\n", READ_ONCE(g_sa_debug_enabled));
	return 0;
}

static ssize_t sa_debug_enabled_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	unsigned int val;

	if (kstrtouint_from_user(buf, count, 0, &val))
		return -EINVAL;
	WRITE_ONCE(g_sa_debug_enabled, !!val);
	return count;
}

static int sa_debug_enabled_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_debug_enabled_show, NULL);
}

static const struct proc_ops sa_debug_enabled_fops = {
	.proc_open	= sa_debug_enabled_open,
	.proc_read	= seq_read,
	.proc_write	= sa_debug_enabled_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_im_flag_show(struct seq_file *m, void *v)
{
	seq_puts(m, "Can not find task\n");
	return 0;
}

static ssize_t sa_im_flag_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	return count;
}

static int sa_im_flag_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_im_flag_show, NULL);
}

static const struct proc_ops sa_im_flag_fops = {
	.proc_open	= sa_im_flag_open,
	.proc_read	= seq_read,
	.proc_write	= sa_im_flag_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_impt_task_show(struct seq_file *m, void *v)
{
	unsigned int top = READ_ONCE(fg_uid_cnt) ? READ_ONCE(fg_uids[0]) : 0;

	seq_printf(m, "top(%u 0) au(0)\n", top);
	return 0;
}

static ssize_t sa_impt_task_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	return count;
}

static int sa_impt_task_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_impt_task_show, NULL);
}

static const struct proc_ops sa_impt_task_fops = {
	.proc_open	= sa_impt_task_open,
	.proc_read	= seq_read,
	.proc_write	= sa_impt_task_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int sa_tpd_invalid_show(struct seq_file *m, void *v)
{
	seq_puts(m, "Invalid Operation\n");
	return 0;
}

static ssize_t sa_tpd_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	int val;

	if (!kstrtoint_from_user(buf, count, 0, &val))
		WRITE_ONCE(g_sa_tpd_id, val);
	return count;
}

static int sa_tpd_invalid_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_tpd_invalid_show, NULL);
}

static const struct proc_ops sa_tpd_fops = {
	.proc_open	= sa_tpd_invalid_open,
	.proc_read	= seq_read,
	.proc_write	= sa_tpd_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t sa_tpd_task_read(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	return 0;
}

static const struct proc_ops sa_tpd_task_fops = {
	.proc_read	= sa_tpd_task_read,
	.proc_write	= sa_tpd_write,
	.proc_lseek	= default_llseek,
};

static ssize_t sa_ux_task_app_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	/* Matches live sapphire behavior (ux_task_app -> EIO) */
	return -EIO;
}

static const struct proc_ops sa_ux_task_app_fops = {
	.proc_read	= sa_ux_task_app_read,
	.proc_write	= sa_ux_task_write,
	.proc_lseek	= noop_llseek,
};

static int __init oplus_sched_assist_init(void)
{
	int ret;

	sa_init_cpu_topology();

	sa_sched_root = oplus_sched_get_root_dir();
	if (sa_sched_root)
		sa_dir = proc_mkdir("sched_assist", sa_sched_root);
	if (sa_dir) {
		proc_create("debug_enabled", 0666, sa_dir, &sa_debug_enabled_fops);
		proc_create("im_flag", 0666, sa_dir, &sa_im_flag_fops);
		proc_create("im_flag_app", 0666, sa_dir, &sa_im_flag_fops);
		proc_create("sched_assist_enabled", 0664, sa_dir, &sa_enabled_fops);
		proc_create("sched_assist_scene", 0664, sa_dir, &sa_scene_fops);
		proc_create("sched_impt_task", 0666, sa_dir, &sa_impt_task_fops);
		proc_create("tpd_cmds", 0666, sa_dir, &sa_tpd_fops);
		proc_create("tpd_id", 0666, sa_dir, &sa_tpd_fops);
		proc_create("tpd_task", 0666, sa_dir, &sa_tpd_task_fops);
		proc_create("ux_min_uclamp", 0664, sa_dir, &sa_uclamp_fops);
		proc_create("ux_sf_uclamp", 0664, sa_dir, &sa_sf_uclamp_fops);
		proc_create("fg_uid", 0664, sa_dir, &sa_fg_uid_fops);
		proc_create("ux_task", 0664, sa_dir, &sa_ux_task_fops);
		proc_create("ux_task_app", 0666, sa_dir, &sa_ux_task_app_fops);
		proc_create("debug_info", 0444, sa_dir, &sa_debug_fops);
	}

	ret = register_trace_android_rvh_uclamp_eff_get(sa_uclamp_eff_get, NULL);
	if (!ret)
		oplus_fbg_set_sa_owns_uclamp(true);
	else
		pr_warn("uclamp_eff_get hook unavailable: %d\n", ret);
	return 0;
}

/* android_rvh_uclamp_eff_get is a restricted hook (cannot be unregistered). */
module_init(oplus_sched_assist_init);

MODULE_DESCRIPTION("Oplus sched_assist UX/VIP helper for SM6225 (4+4) Linux 6.18");
MODULE_LICENSE("GPL v2");
