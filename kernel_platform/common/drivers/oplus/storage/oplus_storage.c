// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SM6225 Oplus storage info & lockless per-CPU io_metrics (Linux 6.18).
 * Shares /proc/oplus_storage with oplus_file_monitor (fmonitor) cleanly.
 */
#define pr_fmt(fmt) "oplus_storage: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/atomic.h>
#include <trace/events/block.h>
#include <soc/oplus/boot/boot_mode.h>

struct oplus_io_stat {
	u64 read_reqs;
	u64 write_reqs;
	u64 read_bytes;
	u64 write_bytes;
	u64 io_errors;
};

static DEFINE_PER_CPU(struct oplus_io_stat, oplus_io_pcpu);
static struct proc_dir_entry *g_oplus_storage_root;
static DEFINE_MUTEX(g_oplus_storage_lock);
static atomic_t io_metrics_enabled = ATOMIC_INIT(1);

struct proc_dir_entry *oplus_storage_proc_root(void)
{
	mutex_lock(&g_oplus_storage_lock);
	if (!g_oplus_storage_root)
		g_oplus_storage_root = proc_mkdir("oplus_storage", NULL);
	mutex_unlock(&g_oplus_storage_lock);
	return g_oplus_storage_root;
}
EXPORT_SYMBOL_GPL(oplus_storage_proc_root);

static void oplus_io_complete_cb(void *unused, struct request *rq,
				 blk_status_t error, unsigned int nr_bytes)
{
	struct oplus_io_stat *s;

	if (!atomic_read(&io_metrics_enabled) || !rq)
		return;
	s = this_cpu_ptr(&oplus_io_pcpu);
	if (error)
		s->io_errors++;
	if (rq_data_dir(rq) == WRITE) {
		s->write_reqs++;
		s->write_bytes += nr_bytes;
	} else {
		s->read_reqs++;
		s->read_bytes += nr_bytes;
	}
}

static int io_metrics_show(struct seq_file *m, void *v)
{
	int cpu;
	u64 rr = 0, wr = 0, rb = 0, wb = 0, err = 0;

	for_each_possible_cpu(cpu) {
		struct oplus_io_stat *s = per_cpu_ptr(&oplus_io_pcpu, cpu);

		rr += READ_ONCE(s->read_reqs);
		wr += READ_ONCE(s->write_reqs);
		rb += READ_ONCE(s->read_bytes);
		wb += READ_ONCE(s->write_bytes);
		err += READ_ONCE(s->io_errors);
	}

	seq_printf(m,
		   "enabled=%d\n"
		   "read_reqs=%llu read_kb=%llu\n"
		   "write_reqs=%llu write_kb=%llu\n"
		   "io_errors=%llu\n",
		   atomic_read(&io_metrics_enabled),
		   (unsigned long long)rr, (unsigned long long)(rb >> 10),
		   (unsigned long long)wr, (unsigned long long)(wb >> 10),
		   (unsigned long long)err);
	return 0;
}

static int io_metrics_open(struct inode *inode, struct file *file)
{
	return single_open(file, io_metrics_show, NULL);
}

static const struct proc_ops io_metrics_ops = {
	.proc_open	= io_metrics_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int storage_info_show(struct seq_file *m, void *v)
{
	seq_puts(m, "platform=SM6225 device=sapphire bus=UFS\n");
	return 0;
}

static int storage_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, storage_info_show, NULL);
}

static const struct proc_ops storage_info_ops = {
	.proc_open	= storage_info_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_storage_init(void)
{
	struct proc_dir_entry *root = oplus_storage_proc_root();
	int ret;

	if (!root)
		return -ENOMEM;

	proc_create("io_metrics", 0444, root, &io_metrics_ops);
	proc_create("storage_info", 0444, root, &storage_info_ops);

	if (oplus_is_recovery_mode())
		return 0;

	ret = register_trace_block_rq_complete(oplus_io_complete_cb, NULL);
	if (ret)
		pr_err("block_rq_complete trace hook failed: %d\n", ret);
	return 0;
}
late_initcall(oplus_storage_init);

MODULE_DESCRIPTION("Oplus storage io_metrics built-in for SM6225 / Linux 6.18");
MODULE_LICENSE("GPL v2");
