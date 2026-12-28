// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus exit_mm optimization (/proc/oplus_exit_mm_opitimize) for Linux 6.18.
 * Preserves the exact live directory typo "oplus_exit_mm_opitimize".
 * Uses Linux 6.18 maple_tree VMA_ITERATOR / for_each_vma() API safely.
 */
#define pr_fmt(fmt) "oplus_exit_mm: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/mmap_lock.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/string.h>

/* Exact typo matching ColorOS & live sapphire device */
#define EXIT_MM_PROC_DIR	"oplus_exit_mm_opitimize"
#define EXIT_MM_MEMCG_MAX	256

static struct proc_dir_entry *exit_mm_dir;
static DEFINE_MUTEX(exit_mm_lock);
static atomic_t g_exit_mm_enable = ATOMIC_INIT(0);
static atomic64_t g_reclaimed_count = ATOMIC64_INIT(0);
static atomic64_t g_reclaimed_pages = ATOMIC64_INIT(0);
static char g_memcg_name[EXIT_MM_MEMCG_MAX];

/* Safe Linux 6.18 maple-tree helper for anonymous private VMA counting/zap */
unsigned long oplus_exit_mm_scan_vmas(struct mm_struct *mm, bool do_zap)
{
	struct vm_area_struct *vma;
	unsigned long pages = 0;

	if (!mm || !atomic_read(&g_exit_mm_enable))
		return 0;

	if (!mmap_read_trylock(mm))
		return 0;

	{
		VMA_ITERATOR(vmi, mm, 0);

		for_each_vma(vmi, vma) {
			if (vma_is_anonymous(vma) && !(vma->vm_flags & VM_SHARED) &&
			    !(vma->vm_flags & (VM_LOCKED | VM_SPECIAL | VM_PFNMAP))) {
				unsigned long nr = vma_pages(vma);

				pages += nr;
				if (do_zap && nr > 0)
					zap_page_range_single(vma, vma->vm_start,
							      vma->vm_end - vma->vm_start,
							      NULL);
			}
		}
	}

	mmap_read_unlock(mm);
	if (pages > 0 && do_zap) {
		atomic64_inc(&g_reclaimed_count);
		atomic64_add(pages, &g_reclaimed_pages);
	}
	return pages;
}
EXPORT_SYMBOL_GPL(oplus_exit_mm_scan_vmas);

static ssize_t enable_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	char kbuf[16];
	int len = scnprintf(kbuf, sizeof(kbuf), "%d\n", atomic_read(&g_exit_mm_enable));

	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static ssize_t enable_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	char kbuf[16];
	int val;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtoint(strim(kbuf), 0, &val))
		return -EINVAL;
	atomic_set(&g_exit_mm_enable, !!val);
	return count;
}

static const struct proc_ops exit_mm_enable_fops = {
	.proc_read	= enable_read,
	.proc_write	= enable_write,
	.proc_lseek	= default_llseek,
};

static int exit_mm_stat_show(struct seq_file *m, void *v)
{
	seq_printf(m, "reclaimed_count  %llu\nreclaimed_pages %llu\n",
		   (unsigned long long)atomic64_read(&g_reclaimed_count),
		   (unsigned long long)atomic64_read(&g_reclaimed_pages));
	return 0;
}

static int exit_mm_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, exit_mm_stat_show, NULL);
}

static const struct proc_ops exit_mm_stat_fops = {
	.proc_open	= exit_mm_stat_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t memcg_name_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	/* Matches live sapphire behavior (/proc/oplus_exit_mm_opitimize/memcg_name -> EIO) */
	return -EIO;
}

static ssize_t memcg_name_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	char kbuf[EXIT_MM_MEMCG_MAX];
	size_t len = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	mutex_lock(&exit_mm_lock);
	strscpy(g_memcg_name, strim(kbuf), sizeof(g_memcg_name));
	mutex_unlock(&exit_mm_lock);
	return count;
}

static const struct proc_ops memcg_name_fops = {
	.proc_read	= memcg_name_read,
	.proc_write	= memcg_name_write,
	.proc_lseek	= noop_llseek,
};

static ssize_t memcg_name_show_read(struct file *file, char __user *buf,
				    size_t count, loff_t *ppos)
{
	char kbuf[EXIT_MM_MEMCG_MAX];
	int len;

	mutex_lock(&exit_mm_lock);
	len = scnprintf(kbuf, sizeof(kbuf), "%s", g_memcg_name);
	mutex_unlock(&exit_mm_lock);
	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static const struct proc_ops memcg_name_show_fops = {
	.proc_read	= memcg_name_show_read,
	.proc_lseek	= default_llseek,
};

static int __init oplus_exit_mm_init(void)
{
	exit_mm_dir = proc_mkdir(EXIT_MM_PROC_DIR, NULL);
	if (!exit_mm_dir)
		return -ENOMEM;

	proc_create("enable", 0666, exit_mm_dir, &exit_mm_enable_fops);
	proc_create("exit_mm_stat", 0444, exit_mm_dir, &exit_mm_stat_fops);
	proc_create("memcg_name", 0666, exit_mm_dir, &memcg_name_fops);
	proc_create("memcg_name_show", 0444, exit_mm_dir, &memcg_name_show_fops);
	return 0;
}
late_initcall(oplus_exit_mm_init);

MODULE_DESCRIPTION("Oplus exit_mm optimize interface (6.18 maple_tree safe)");
MODULE_LICENSE("GPL v2");
