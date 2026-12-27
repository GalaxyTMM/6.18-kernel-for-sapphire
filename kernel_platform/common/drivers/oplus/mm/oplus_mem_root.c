// SPDX-License-Identifier: GPL-2.0-only
#include <linux/proc_fs.h>
#include <linux/mutex.h>
#include <linux/module.h>

static struct proc_dir_entry *g_oplus_mem_root;
static DEFINE_MUTEX(g_oplus_mem_lock);

struct proc_dir_entry *oplus_mem_proc_root(void)
{
	mutex_lock(&g_oplus_mem_lock);
	if (!g_oplus_mem_root)
		g_oplus_mem_root = proc_mkdir("oplus_mem", NULL);
	mutex_unlock(&g_oplus_mem_lock);
	return g_oplus_mem_root;
}
EXPORT_SYMBOL_GPL(oplus_mem_proc_root);
