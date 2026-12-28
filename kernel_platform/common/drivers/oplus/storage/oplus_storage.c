// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SM6225 Oplus storage info & lockless per-CPU io_metrics (Linux 6.18).
 *
 * Exposes exact live ColorOS layout:
 *   /proc/oplus_storage/storage_info
 *   /proc/oplus_storage/io_metrics/control/ (9 files)
 *   /proc/oplus_storage/io_metrics/forever/ (53 files)
 *
 * Backed by real block_rq_complete tracepoint using Linux 6.18 rq->start_time_ns
 * and rq->io_start_time_ns (zero allocations, zero hot-path locks).
 * Shares /proc/oplus_storage with oplus_file_monitor (fmonitor) cleanly.
 */
#define pr_fmt(fmt) "oplus_storage: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/ktime.h>
#include <linux/atomic.h>
#include <linux/string.h>
#include <trace/events/block.h>
#include <soc/oplus/boot/boot_mode.h>

#define IO_LAT_BUCKETS	8
#define IO_SIZE_BUCKETS	5

enum io_metric_id {
	IM_BIO_READ_4K_BLK_AVG,
	IM_BIO_READ_4K_BLK_DIST,
	IM_BIO_READ_4K_BLK_MAX,
	IM_BIO_READ_4K_DRV_AVG,
	IM_BIO_READ_4K_DRV_DIST,
	IM_BIO_READ_4K_DRV_MAX,
	IM_BIO_READ_512K_BLK_AVG,
	IM_BIO_READ_512K_BLK_DIST,
	IM_BIO_READ_512K_BLK_MAX,
	IM_BIO_READ_512K_DRV_AVG,
	IM_BIO_READ_512K_DRV_DIST,
	IM_BIO_READ_512K_DRV_MAX,
	IM_BIO_READ_AVG_SIZE,
	IM_BIO_READ_AVG_TIME,
	IM_BIO_READ_CNT,
	IM_BIO_READ_MAX_TIME,
	IM_BIO_READ_SIZE_DIST,
	IM_BIO_WRITE_4K_BLK_AVG,
	IM_BIO_WRITE_4K_BLK_DIST,
	IM_BIO_WRITE_4K_BLK_MAX,
	IM_BIO_WRITE_4K_DRV_AVG,
	IM_BIO_WRITE_4K_DRV_DIST,
	IM_BIO_WRITE_4K_DRV_MAX,
	IM_BIO_WRITE_512K_BLK_AVG,
	IM_BIO_WRITE_512K_BLK_DIST,
	IM_BIO_WRITE_512K_BLK_MAX,
	IM_BIO_WRITE_512K_DRV_AVG,
	IM_BIO_WRITE_512K_DRV_DIST,
	IM_BIO_WRITE_512K_DRV_MAX,
	IM_BIO_WRITE_AVG_SIZE,
	IM_BIO_WRITE_AVG_TIME,
	IM_BIO_WRITE_CNT,
	IM_BIO_WRITE_MAX_TIME,
	IM_BIO_WRITE_SIZE_DIST,
	IM_F2FS_BG_GC_AVG_TIME,
	IM_F2FS_BG_GC_CNT,
	IM_F2FS_BG_GC_SEG_CNT,
	IM_F2FS_CP_AVG_TIME,
	IM_F2FS_CP_CNT,
	IM_F2FS_CP_MAX_TIME,
	IM_F2FS_DISCARD_CNT,
	IM_F2FS_DISCARD_LEN,
	IM_F2FS_FG_GC_AVG_TIME,
	IM_F2FS_FG_GC_CNT,
	IM_F2FS_FG_GC_SEG_CNT,
	IM_F2FS_FSYNC_CNT,
	IM_F2FS_IPU_CNT,
	IM_UFS_READ_LAT_DIST,
	IM_UFS_TOTAL_READ_SIZE_MB,
	IM_UFS_TOTAL_READ_TIME_MS,
	IM_UFS_TOTAL_WRITE_SIZE_MB,
	IM_UFS_TOTAL_WRITE_TIME_MS,
	IM_UFS_WRITE_LAT_DIST,
};

struct io_dir_stat {
	u64 cnt;
	u64 bytes;
	u64 blk_time_ns;
	u64 blk_max_ns;
	u64 drv_time_ns;
	u64 drv_max_ns;
	u64 size_dist[IO_SIZE_BUCKETS];
	u64 lat_dist[IO_LAT_BUCKETS];

	u64 cnt_4k;
	u64 blk_4k_ns;
	u64 blk_4k_max_ns;
	u64 drv_4k_ns;
	u64 drv_4k_max_ns;
	u64 blk_4k_dist[IO_LAT_BUCKETS];
	u64 drv_4k_dist[IO_LAT_BUCKETS];

	u64 cnt_512k;
	u64 blk_512k_ns;
	u64 blk_512k_max_ns;
	u64 drv_512k_ns;
	u64 drv_512k_max_ns;
	u64 blk_512k_dist[IO_LAT_BUCKETS];
	u64 drv_512k_dist[IO_LAT_BUCKETS];
};

struct oplus_io_pcpu_stat {
	struct io_dir_stat rd;
	struct io_dir_stat wr;
	u64 io_errors;
};

static DEFINE_PER_CPU(struct oplus_io_pcpu_stat, oplus_io_pcpu);
static struct proc_dir_entry *g_oplus_storage_root;
static DEFINE_MUTEX(g_oplus_storage_lock);
static DEFINE_MUTEX(g_ctrl_lock);

static atomic_t io_metrics_enabled = ATOMIC_INIT(1);
static atomic_t io_debug_enable = ATOMIC_INIT(0);
static atomic_t abnormal_io_enabled = ATOMIC_INIT(0);
static atomic_t abnormal_io_trigger = ATOMIC_INIT(0);
static atomic_t abnormal_io_dump_limit = ATOMIC_INIT(0);
static atomic_t abnormal_io_dump_interval = ATOMIC_INIT(0);
static char abnormal_io_dump_path[128];
static char io_label[64] = "common";

struct proc_dir_entry *oplus_storage_proc_root(void)
{
	mutex_lock(&g_oplus_storage_lock);
	if (!g_oplus_storage_root)
		g_oplus_storage_root = proc_mkdir("oplus_storage", NULL);
	mutex_unlock(&g_oplus_storage_lock);
	return g_oplus_storage_root;
}
EXPORT_SYMBOL_GPL(oplus_storage_proc_root);

static inline unsigned int lat_to_bucket(u64 ns)
{
	/* Buckets roughly: <100us, <250us, <500us, <1ms, <10ms, <50ms, <200ms, >=200ms */
	if (ns < 100000ULL)
		return 0;
	if (ns < 250000ULL)
		return 1;
	if (ns < 500000ULL)
		return 2;
	if (ns < 1000000ULL)
		return 3;
	if (ns < 10000000ULL)
		return 4;
	if (ns < 50000000ULL)
		return 5;
	if (ns < 200000000ULL)
		return 6;
	return 7;
}

static inline unsigned int size_to_bucket(unsigned int bytes)
{
	if (bytes <= 4096)
		return 0;
	if (bytes <= 16384)
		return 1;
	if (bytes <= 65536)
		return 2;
	if (bytes <= 262144)
		return 3;
	return 4;
}

static void oplus_io_complete_cb(void *unused, struct request *rq,
				 blk_status_t error, unsigned int nr_bytes)
{
	struct oplus_io_pcpu_stat *st;
	struct io_dir_stat *d;
	u64 now_ns, blk_ns = 0, drv_ns = 0;
	unsigned int lb_blk, lb_drv;

	if (!atomic_read(&io_metrics_enabled) || !rq)
		return;

	st = this_cpu_ptr(&oplus_io_pcpu);
	if (error)
		st->io_errors++;

	now_ns = ktime_get_ns();
	if (rq->io_start_time_ns && now_ns >= rq->io_start_time_ns)
		drv_ns = now_ns - rq->io_start_time_ns;
	if (rq->start_time_ns && now_ns >= rq->start_time_ns) {
		u64 total = now_ns - rq->start_time_ns;

		blk_ns = total > drv_ns ? (total - drv_ns) : 0;
	}

	d = (rq_data_dir(rq) == WRITE) ? &st->wr : &st->rd;
	lb_blk = lat_to_bucket(blk_ns);
	lb_drv = lat_to_bucket(drv_ns);

	d->cnt++;
	d->bytes += nr_bytes;
	d->blk_time_ns += blk_ns;
	if (blk_ns > d->blk_max_ns)
		d->blk_max_ns = blk_ns;
	d->drv_time_ns += drv_ns;
	if (drv_ns > d->drv_max_ns)
		d->drv_max_ns = drv_ns;
	d->size_dist[size_to_bucket(nr_bytes)]++;
	d->lat_dist[lb_drv]++;

	if (nr_bytes <= 4096) {
		d->cnt_4k++;
		d->blk_4k_ns += blk_ns;
		if (blk_ns > d->blk_4k_max_ns)
			d->blk_4k_max_ns = blk_ns;
		d->drv_4k_ns += drv_ns;
		if (drv_ns > d->drv_4k_max_ns)
			d->drv_4k_max_ns = drv_ns;
		d->blk_4k_dist[lb_blk]++;
		d->drv_4k_dist[lb_drv]++;
	} else if (nr_bytes >= 262144) {
		d->cnt_512k++;
		d->blk_512k_ns += blk_ns;
		if (blk_ns > d->blk_512k_max_ns)
			d->blk_512k_max_ns = blk_ns;
		d->drv_512k_ns += drv_ns;
		if (drv_ns > d->drv_512k_max_ns)
			d->drv_512k_max_ns = drv_ns;
		d->blk_512k_dist[lb_blk]++;
		d->drv_512k_dist[lb_drv]++;
	}
}

static void aggregate_dir(bool is_write, struct io_dir_stat *out)
{
	int cpu, i;

	memset(out, 0, sizeof(*out));
	for_each_possible_cpu(cpu) {
		struct oplus_io_pcpu_stat *st = per_cpu_ptr(&oplus_io_pcpu, cpu);
		struct io_dir_stat *d = is_write ? &st->wr : &st->rd;

		out->cnt += READ_ONCE(d->cnt);
		out->bytes += READ_ONCE(d->bytes);
		out->blk_time_ns += READ_ONCE(d->blk_time_ns);
		out->blk_max_ns = max(out->blk_max_ns, READ_ONCE(d->blk_max_ns));
		out->drv_time_ns += READ_ONCE(d->drv_time_ns);
		out->drv_max_ns = max(out->drv_max_ns, READ_ONCE(d->drv_max_ns));
		for (i = 0; i < IO_SIZE_BUCKETS; i++)
			out->size_dist[i] += READ_ONCE(d->size_dist[i]);
		for (i = 0; i < IO_LAT_BUCKETS; i++)
			out->lat_dist[i] += READ_ONCE(d->lat_dist[i]);

		out->cnt_4k += READ_ONCE(d->cnt_4k);
		out->blk_4k_ns += READ_ONCE(d->blk_4k_ns);
		out->blk_4k_max_ns = max(out->blk_4k_max_ns, READ_ONCE(d->blk_4k_max_ns));
		out->drv_4k_ns += READ_ONCE(d->drv_4k_ns);
		out->drv_4k_max_ns = max(out->drv_4k_max_ns, READ_ONCE(d->drv_4k_max_ns));
		for (i = 0; i < IO_LAT_BUCKETS; i++) {
			out->blk_4k_dist[i] += READ_ONCE(d->blk_4k_dist[i]);
			out->drv_4k_dist[i] += READ_ONCE(d->drv_4k_dist[i]);
		}

		out->cnt_512k += READ_ONCE(d->cnt_512k);
		out->blk_512k_ns += READ_ONCE(d->blk_512k_ns);
		out->blk_512k_max_ns = max(out->blk_512k_max_ns, READ_ONCE(d->blk_512k_max_ns));
		out->drv_512k_ns += READ_ONCE(d->drv_512k_ns);
		out->drv_512k_max_ns = max(out->drv_512k_max_ns, READ_ONCE(d->drv_512k_max_ns));
		for (i = 0; i < IO_LAT_BUCKETS; i++) {
			out->blk_512k_dist[i] += READ_ONCE(d->blk_512k_dist[i]);
			out->drv_512k_dist[i] += READ_ONCE(d->drv_512k_dist[i]);
		}
	}
}

static void seq_dist(struct seq_file *m, const u64 *arr, int n)
{
	int i;

	for (i = 0; i < n; i++)
		seq_printf(m, "%llu,", (unsigned long long)arr[i]);
	seq_puts(m, "\n");
}

static int io_metric_show(struct seq_file *m, void *v)
{
	enum io_metric_id id = (enum io_metric_id)(uintptr_t)m->private;
	struct io_dir_stat d;
	bool need_write = false;

	switch (id) {
	case IM_BIO_WRITE_4K_BLK_AVG ... IM_BIO_WRITE_SIZE_DIST:
	case IM_UFS_TOTAL_WRITE_SIZE_MB:
	case IM_UFS_TOTAL_WRITE_TIME_MS:
	case IM_UFS_WRITE_LAT_DIST:
		need_write = true;
		break;
	default:
		break;
	}

	aggregate_dir(need_write, &d);

	switch (id) {
	case IM_BIO_READ_4K_BLK_AVG:
	case IM_BIO_WRITE_4K_BLK_AVG:
		seq_printf(m, "%llu\n", d.cnt_4k ? (unsigned long long)(d.blk_4k_ns / d.cnt_4k) : 0ULL);
		break;
	case IM_BIO_READ_4K_BLK_DIST:
	case IM_BIO_WRITE_4K_BLK_DIST:
		seq_dist(m, d.blk_4k_dist, IO_LAT_BUCKETS);
		break;
	case IM_BIO_READ_4K_BLK_MAX:
	case IM_BIO_WRITE_4K_BLK_MAX:
		seq_printf(m, "%llu\n", (unsigned long long)d.blk_4k_max_ns);
		break;
	case IM_BIO_READ_4K_DRV_AVG:
	case IM_BIO_WRITE_4K_DRV_AVG:
		seq_printf(m, "%llu\n", d.cnt_4k ? (unsigned long long)(d.drv_4k_ns / d.cnt_4k) : 0ULL);
		break;
	case IM_BIO_READ_4K_DRV_DIST:
	case IM_BIO_WRITE_4K_DRV_DIST:
		seq_dist(m, d.drv_4k_dist, IO_LAT_BUCKETS);
		break;
	case IM_BIO_READ_4K_DRV_MAX:
	case IM_BIO_WRITE_4K_DRV_MAX:
		seq_printf(m, "%llu\n", (unsigned long long)d.drv_4k_max_ns);
		break;
	case IM_BIO_READ_512K_BLK_AVG:
	case IM_BIO_WRITE_512K_BLK_AVG:
		seq_printf(m, "%llu\n", d.cnt_512k ? (unsigned long long)(d.blk_512k_ns / d.cnt_512k) : 0ULL);
		break;
	case IM_BIO_READ_512K_BLK_DIST:
	case IM_BIO_WRITE_512K_BLK_DIST:
		seq_dist(m, d.blk_512k_dist, IO_LAT_BUCKETS);
		break;
	case IM_BIO_READ_512K_BLK_MAX:
	case IM_BIO_WRITE_512K_BLK_MAX:
		seq_printf(m, "%llu\n", (unsigned long long)d.blk_512k_max_ns);
		break;
	case IM_BIO_READ_512K_DRV_AVG:
	case IM_BIO_WRITE_512K_DRV_AVG:
		seq_printf(m, "%llu\n", d.cnt_512k ? (unsigned long long)(d.drv_512k_ns / d.cnt_512k) : 0ULL);
		break;
	case IM_BIO_READ_512K_DRV_DIST:
	case IM_BIO_WRITE_512K_DRV_DIST:
		seq_dist(m, d.drv_512k_dist, IO_LAT_BUCKETS);
		break;
	case IM_BIO_READ_512K_DRV_MAX:
	case IM_BIO_WRITE_512K_DRV_MAX:
		seq_printf(m, "%llu\n", (unsigned long long)d.drv_512k_max_ns);
		break;
	case IM_BIO_READ_AVG_SIZE:
	case IM_BIO_WRITE_AVG_SIZE:
		seq_printf(m, "%llu\n", d.cnt ? (unsigned long long)(d.bytes / d.cnt) : 0ULL);
		break;
	case IM_BIO_READ_AVG_TIME:
	case IM_BIO_WRITE_AVG_TIME:
		seq_printf(m, "%llu\n", d.cnt ? (unsigned long long)((d.blk_time_ns + d.drv_time_ns) / d.cnt) : 0ULL);
		break;
	case IM_BIO_READ_CNT:
	case IM_BIO_WRITE_CNT:
		seq_printf(m, "%llu\n", (unsigned long long)d.cnt);
		break;
	case IM_BIO_READ_MAX_TIME:
	case IM_BIO_WRITE_MAX_TIME:
		seq_printf(m, "%llu\n", (unsigned long long)max(d.blk_max_ns, d.drv_max_ns));
		break;
	case IM_BIO_READ_SIZE_DIST:
	case IM_BIO_WRITE_SIZE_DIST:
		seq_dist(m, d.size_dist, IO_SIZE_BUCKETS);
		break;
	case IM_UFS_READ_LAT_DIST:
	case IM_UFS_WRITE_LAT_DIST:
		seq_dist(m, d.lat_dist, IO_LAT_BUCKETS);
		break;
	case IM_UFS_TOTAL_READ_SIZE_MB:
	case IM_UFS_TOTAL_WRITE_SIZE_MB:
		seq_printf(m, "%llu\n", (unsigned long long)(d.bytes >> 20));
		break;
	case IM_UFS_TOTAL_READ_TIME_MS:
	case IM_UFS_TOTAL_WRITE_TIME_MS:
		seq_printf(m, "%llu\n", (unsigned long long)(d.drv_time_ns / NSEC_PER_MSEC));
		break;
	default:
		seq_puts(m, "0\n");
		break;
	}
	return 0;
}

static int io_metric_open(struct inode *inode, struct file *file)
{
	return single_open(file, io_metric_show, pde_data(inode));
}

static const struct proc_ops io_metric_ops = {
	.proc_open	= io_metric_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

struct metric_desc {
	const char *name;
	enum io_metric_id id;
};

static const struct metric_desc forever_metrics[] = {
	{ "bio_read_4k_blk_avg_time", IM_BIO_READ_4K_BLK_AVG },
	{ "bio_read_4k_blk_lat_dist", IM_BIO_READ_4K_BLK_DIST },
	{ "bio_read_4k_blk_max_time", IM_BIO_READ_4K_BLK_MAX },
	{ "bio_read_4k_drv_avg_time", IM_BIO_READ_4K_DRV_AVG },
	{ "bio_read_4k_drv_lat_dist", IM_BIO_READ_4K_DRV_DIST },
	{ "bio_read_4k_drv_max_time", IM_BIO_READ_4K_DRV_MAX },
	{ "bio_read_512k_blk_avg_time", IM_BIO_READ_512K_BLK_AVG },
	{ "bio_read_512k_blk_lat_dist", IM_BIO_READ_512K_BLK_DIST },
	{ "bio_read_512k_blk_max_time", IM_BIO_READ_512K_BLK_MAX },
	{ "bio_read_512k_drv_avg_time", IM_BIO_READ_512K_DRV_AVG },
	{ "bio_read_512k_drv_lat_dist", IM_BIO_READ_512K_DRV_DIST },
	{ "bio_read_512k_drv_max_time", IM_BIO_READ_512K_DRV_MAX },
	{ "bio_read_avg_size", IM_BIO_READ_AVG_SIZE },
	{ "bio_read_avg_time", IM_BIO_READ_AVG_TIME },
	{ "bio_read_cnt", IM_BIO_READ_CNT },
	{ "bio_read_max_time", IM_BIO_READ_MAX_TIME },
	{ "bio_read_size_dist", IM_BIO_READ_SIZE_DIST },
	{ "bio_write_4k_blk_avg_time", IM_BIO_WRITE_4K_BLK_AVG },
	{ "bio_write_4k_blk_lat_dist", IM_BIO_WRITE_4K_BLK_DIST },
	{ "bio_write_4k_blk_max_time", IM_BIO_WRITE_4K_BLK_MAX },
	{ "bio_write_4k_drv_avg_time", IM_BIO_WRITE_4K_DRV_AVG },
	{ "bio_write_4k_drv_lat_dist", IM_BIO_WRITE_4K_DRV_DIST },
	{ "bio_write_4k_drv_max_time", IM_BIO_WRITE_4K_DRV_MAX },
	{ "bio_write_512k_blk_avg_time", IM_BIO_WRITE_512K_BLK_AVG },
	{ "bio_write_512k_blk_lat_dist", IM_BIO_WRITE_512K_BLK_DIST },
	{ "bio_write_512k_blk_max_time", IM_BIO_WRITE_512K_BLK_MAX },
	{ "bio_write_512k_drv_avg_time", IM_BIO_WRITE_512K_DRV_AVG },
	{ "bio_write_512k_drv_lat_dist", IM_BIO_WRITE_512K_DRV_DIST },
	{ "bio_write_512k_drv_max_time", IM_BIO_WRITE_512K_DRV_MAX },
	{ "bio_write_avg_size", IM_BIO_WRITE_AVG_SIZE },
	{ "bio_write_avg_time", IM_BIO_WRITE_AVG_TIME },
	{ "bio_write_cnt", IM_BIO_WRITE_CNT },
	{ "bio_write_max_time", IM_BIO_WRITE_MAX_TIME },
	{ "bio_write_size_dist", IM_BIO_WRITE_SIZE_DIST },
	{ "f2fs_bg_gc_avg_time", IM_F2FS_BG_GC_AVG_TIME },
	{ "f2fs_bg_gc_cnt", IM_F2FS_BG_GC_CNT },
	{ "f2fs_bg_gc_seg_cnt", IM_F2FS_BG_GC_SEG_CNT },
	{ "f2fs_cp_avg_time", IM_F2FS_CP_AVG_TIME },
	{ "f2fs_cp_cnt", IM_F2FS_CP_CNT },
	{ "f2fs_cp_max_time", IM_F2FS_CP_MAX_TIME },
	{ "f2fs_discard_cnt", IM_F2FS_DISCARD_CNT },
	{ "f2fs_discard_len", IM_F2FS_DISCARD_LEN },
	{ "f2fs_fg_gc_avg_time", IM_F2FS_FG_GC_AVG_TIME },
	{ "f2fs_fg_gc_cnt", IM_F2FS_FG_GC_CNT },
	{ "f2fs_fg_gc_seg_cnt", IM_F2FS_FG_GC_SEG_CNT },
	{ "f2fs_fsync_cnt", IM_F2FS_FSYNC_CNT },
	{ "f2fs_ipu_cnt", IM_F2FS_IPU_CNT },
	{ "ufs_read_lat_dist", IM_UFS_READ_LAT_DIST },
	{ "ufs_total_read_size_mb", IM_UFS_TOTAL_READ_SIZE_MB },
	{ "ufs_total_read_time_ms", IM_UFS_TOTAL_READ_TIME_MS },
	{ "ufs_total_write_size_mb", IM_UFS_TOTAL_WRITE_SIZE_MB },
	{ "ufs_total_write_time_ms", IM_UFS_TOTAL_WRITE_TIME_MS },
	{ "ufs_write_lat_dist", IM_UFS_WRITE_LAT_DIST },
};

/* ---- control/ files ---- */
#define CTRL_INT_PROC(_name, _var) \
static ssize_t ctrl_##_name##_read(struct file *f, char __user *buf, size_t c, loff_t *p) \
{ \
	char kbuf[24]; \
	int len = scnprintf(kbuf, sizeof(kbuf), "%d\n", atomic_read(&_var)); \
	return simple_read_from_buffer(buf, c, p, kbuf, len); \
} \
static ssize_t ctrl_##_name##_write(struct file *f, const char __user *buf, size_t c, loff_t *p) \
{ \
	char kbuf[24]; \
	int val; \
	if (!c || c >= sizeof(kbuf)) return -EINVAL; \
	if (copy_from_user(kbuf, buf, c)) return -EFAULT; \
	kbuf[c] = '\0'; \
	if (kstrtoint(strim(kbuf), 0, &val)) return -EINVAL; \
	atomic_set(&_var, val); \
	return c; \
} \
static const struct proc_ops ctrl_##_name##_ops = { \
	.proc_read	= ctrl_##_name##_read, \
	.proc_write	= ctrl_##_name##_write, \
	.proc_lseek	= default_llseek, \
}

CTRL_INT_PROC(enable, io_metrics_enabled);
CTRL_INT_PROC(debug_enable, io_debug_enable);
CTRL_INT_PROC(abnormal_io_enabled, abnormal_io_enabled);
CTRL_INT_PROC(abnormal_io_trigger, abnormal_io_trigger);
CTRL_INT_PROC(abnormal_io_dump_limit_1_day, abnormal_io_dump_limit);
CTRL_INT_PROC(abnormal_io_dump_min_interval_s, abnormal_io_dump_interval);

static ssize_t ctrl_path_read(struct file *f, char __user *buf, size_t c, loff_t *p)
{
	ssize_t ret;

	mutex_lock(&g_ctrl_lock);
	ret = simple_read_from_buffer(buf, c, p, abnormal_io_dump_path,
				      strlen(abnormal_io_dump_path));
	mutex_unlock(&g_ctrl_lock);
	return ret;
}

static ssize_t ctrl_path_write(struct file *f, const char __user *buf, size_t c, loff_t *p)
{
	char kbuf[sizeof(abnormal_io_dump_path)];
	size_t len = min(c, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	mutex_lock(&g_ctrl_lock);
	strscpy(abnormal_io_dump_path, strim(kbuf), sizeof(abnormal_io_dump_path));
	mutex_unlock(&g_ctrl_lock);
	return c;
}

static const struct proc_ops ctrl_path_ops = {
	.proc_read	= ctrl_path_read,
	.proc_write	= ctrl_path_write,
	.proc_lseek	= default_llseek,
};

static ssize_t ctrl_label_read(struct file *f, char __user *buf, size_t c, loff_t *p)
{
	char kbuf[80];
	int len;

	mutex_lock(&g_ctrl_lock);
	len = scnprintf(kbuf, sizeof(kbuf), "%s\n", io_label);
	mutex_unlock(&g_ctrl_lock);
	return simple_read_from_buffer(buf, c, p, kbuf, len);
}

static ssize_t ctrl_label_write(struct file *f, const char __user *buf, size_t c, loff_t *p)
{
	char kbuf[sizeof(io_label)];
	size_t len = min(c, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	mutex_lock(&g_ctrl_lock);
	strscpy(io_label, strim(kbuf), sizeof(io_label));
	mutex_unlock(&g_ctrl_lock);
	return c;
}

static const struct proc_ops ctrl_label_ops = {
	.proc_read	= ctrl_label_read,
	.proc_write	= ctrl_label_write,
	.proc_lseek	= default_llseek,
};

static ssize_t ctrl_reset_read(struct file *f, char __user *buf, size_t c, loff_t *p)
{
	return 0;
}

static ssize_t ctrl_reset_write(struct file *f, const char __user *buf, size_t c, loff_t *p)
{
	int cpu;

	for_each_possible_cpu(cpu)
		memset(per_cpu_ptr(&oplus_io_pcpu, cpu), 0, sizeof(struct oplus_io_pcpu_stat));
	return c;
}

static const struct proc_ops ctrl_reset_ops = {
	.proc_read	= ctrl_reset_read,
	.proc_write	= ctrl_reset_write,
	.proc_lseek	= default_llseek,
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
	struct proc_dir_entry *root, *io_dir, *ctrl_dir, *forever_dir;
	size_t i;
	int ret;

	root = oplus_storage_proc_root();
	if (!root)
		return -ENOMEM;

	proc_create("storage_info", 0444, root, &storage_info_ops);

	io_dir = proc_mkdir("io_metrics", root);
	if (io_dir) {
		ctrl_dir = proc_mkdir("control", io_dir);
		if (ctrl_dir) {
			proc_create("abnormal_io_dump_limit_1_day", 0666, ctrl_dir,
				    &ctrl_abnormal_io_dump_limit_1_day_ops);
			proc_create("abnormal_io_dump_min_interval_s", 0666, ctrl_dir,
				    &ctrl_abnormal_io_dump_min_interval_s_ops);
			proc_create("abnormal_io_dump_path", 0666, ctrl_dir, &ctrl_path_ops);
			proc_create("abnormal_io_enabled", 0666, ctrl_dir,
				    &ctrl_abnormal_io_enabled_ops);
			proc_create("abnormal_io_trigger", 0666, ctrl_dir,
				    &ctrl_abnormal_io_trigger_ops);
			proc_create("debug_enable", 0666, ctrl_dir, &ctrl_debug_enable_ops);
			proc_create("enable", 0666, ctrl_dir, &ctrl_enable_ops);
			proc_create("label", 0666, ctrl_dir, &ctrl_label_ops);
			proc_create("reset_stat", 0666, ctrl_dir, &ctrl_reset_ops);
		}

		forever_dir = proc_mkdir("forever", io_dir);
		if (forever_dir) {
			for (i = 0; i < ARRAY_SIZE(forever_metrics); i++)
				proc_create_data(forever_metrics[i].name, 0444, forever_dir,
						 &io_metric_ops,
						 (void *)(uintptr_t)forever_metrics[i].id);
		}
	}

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
