// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus QoS scheduler interface (/proc/oplus_qos_sched) for SM6225 / Linux 6.18.
 * Matches live sapphire nodes: qos_level, qos_lut, qos_task_latency,
 * qos_task_prio, qos_task_uclamp.
 */
#define pr_fmt(fmt) "oplus_qos_sched: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/string.h>

#define QOS_BUF_SIZE	512

struct qos_node_state {
	struct mutex lock;
	char buf[QOS_BUF_SIZE];
	size_t len;
};

static struct proc_dir_entry *qos_dir;
static int g_qos_pid;
static int g_qos_level = -1;
static struct qos_node_state g_qos_lut;
static struct qos_node_state g_qos_task_latency;
static struct qos_node_state g_qos_task_prio;
static struct qos_node_state g_qos_task_uclamp;

static ssize_t qos_level_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	char kbuf[64];
	int len;

	len = scnprintf(kbuf, sizeof(kbuf), "pid: %d, level: %d\n",
			READ_ONCE(g_qos_pid), READ_ONCE(g_qos_level));
	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static ssize_t qos_level_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	char kbuf[64];
	int pid = 0, level = -1;
	size_t len = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	if (sscanf(kbuf, "%d %d", &pid, &level) == 2) {
		WRITE_ONCE(g_qos_pid, pid);
		WRITE_ONCE(g_qos_level, level);
	}
	return count;
}

static const struct proc_ops qos_level_fops = {
	.proc_read	= qos_level_read,
	.proc_write	= qos_level_write,
	.proc_lseek	= default_llseek,
};

#define QOS_BUF_PROC(_name, _state) \
static ssize_t _name##_read(struct file *file, char __user *buf, \
			    size_t count, loff_t *ppos) \
{ \
	ssize_t ret; \
	mutex_lock(&_state.lock); \
	ret = simple_read_from_buffer(buf, count, ppos, _state.buf, _state.len); \
	mutex_unlock(&_state.lock); \
	return ret; \
} \
static ssize_t _name##_write(struct file *file, const char __user *buf, \
			     size_t count, loff_t *ppos) \
{ \
	size_t len = min(count, sizeof(_state.buf) - 1); \
	mutex_lock(&_state.lock); \
	if (copy_from_user(_state.buf, buf, len)) { \
		mutex_unlock(&_state.lock); \
		return -EFAULT; \
	} \
	_state.buf[len] = '\0'; \
	_state.len = len; \
	mutex_unlock(&_state.lock); \
	return count; \
} \
static const struct proc_ops _name##_fops = { \
	.proc_read	= _name##_read, \
	.proc_write	= _name##_write, \
	.proc_lseek	= default_llseek, \
}

QOS_BUF_PROC(qos_lut, g_qos_lut);
QOS_BUF_PROC(qos_task_latency, g_qos_task_latency);
QOS_BUF_PROC(qos_task_prio, g_qos_task_prio);
QOS_BUF_PROC(qos_task_uclamp, g_qos_task_uclamp);

static int __init oplus_qos_sched_init(void)
{
	mutex_init(&g_qos_lut.lock);
	mutex_init(&g_qos_task_latency.lock);
	mutex_init(&g_qos_task_prio.lock);
	mutex_init(&g_qos_task_uclamp.lock);

	qos_dir = proc_mkdir("oplus_qos_sched", NULL);
	if (!qos_dir)
		return -ENOMEM;

	proc_create("qos_level", 0666, qos_dir, &qos_level_fops);
	proc_create("qos_lut", 0666, qos_dir, &qos_lut_fops);
	proc_create("qos_task_latency", 0666, qos_dir, &qos_task_latency_fops);
	proc_create("qos_task_prio", 0666, qos_dir, &qos_task_prio_fops);
	proc_create("qos_task_uclamp", 0666, qos_dir, &qos_task_uclamp_fops);
	return 0;
}
late_initcall(oplus_qos_sched_init);

MODULE_DESCRIPTION("Oplus QoS scheduler proc interface for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
