// SPDX-License-Identifier: GPL-2.0
/*
 * A1 IPU driver: /dev/ipu for libimp's TDE and ipu_start_job() for the
 * frame buffer module.
 *
 * The IPU is a descriptor-driven 2D engine. User space (libimp) builds the
 * descriptors itself and hands their bus address to this driver, which
 * queues the chains, starts them one at a time, completes them from the
 * interrupt, and gets a stuck chain out of the way with a reset (a watchdog
 * that looks at how long the chain at the head has been running, whoever
 * waits for it). Every open of /dev/ipu has its own queue of results.
 *
 * Like the vendor's driver this one runs a chain a process names by its bus
 * address without looking at it: whoever can open /dev/ipu can make the
 * block read and write any physical memory, so /dev/ipu means root.
 */
#include <linux/bitmap.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "ipu_a1.h"

#define IPU_CLK_DEFAULT		600000000
#define IPU_CLK_MIN		10000000

static int ipu_clk = IPU_CLK_DEFAULT;
module_param(ipu_clk, int, 0444);
MODULE_PARM_DESC(ipu_clk, "clock of the IPU in Hz (default 600000000)");

static char *pclk_name = "vpll";
module_param(pclk_name, charp, 0444);
MODULE_PARM_DESC(pclk_name, "parent clock of the IPU: sclka, mpll, vpll or epll");

static int print_level;
module_param(print_level, int, 0444);
MODULE_PARM_DESC(print_level, "ignored, accepted so that the vendor module's command lines work");

static const char * const pclk_names[] = { "sclka", "mpll", "vpll", "epll" };

#define NREC			256	/* queued jobs in all */
#define NREC_FB_RESERVE		32	/* records of those that only the frame buffer can take */
#define NREC_PER_FILE		224	/* one open's jobs and results together */
#define POOL_SIZE		SZ_32K	/* descriptors the driver builds itself */
#define POOL_GRAN		64
#define NODE_MAX_WORDS		124	/* payload words of one descriptor */
#define POOL_NGRAN		(POOL_SIZE / POOL_GRAN)
#define RESET_POLLS		1000
#define NDEVS			5	/* TDE, VDEC, JPEG, REGION, FB */
#define WD_MS_USER		2000	/* longest a chain of a process may run */
#define WD_MS_FB		5000	/* and one of the frame buffer */

enum rec_state { REC_FREE, REC_QUEUED, REC_DONE };

/* one per open of /dev/ipu: the results of the jobs it submitted, and nobody else's */
struct a1ipu_file {
	struct list_head done;
	int ndone, npending;
	wait_queue_head_t wq;
};

/* pixels the compressor needs changed, put back after the job */
struct a1ipu_fixup {
	u8 *base;
	u32 step, type;
	u32 saved[16];
	bool applied;
};

struct a1ipu_rec {
	struct list_head node;
	struct ipu_job job;
	u32 hw;			/* the address the hardware is given */
	int gran, ngran;	/* the descriptors in the pool, ngran = 0 if none */
	bool started;
	unsigned int retries;
	unsigned long started_at;
	enum rec_state state;
	u32 res[9];		/* compress results of a frame buffer job */
	struct completion comp;	/* frame buffer jobs wait on this */
	struct a1ipu_file *owner;	/* whose job it is; NULL: frame buffer's, or closed */
	struct a1ipu_fixup fx;
};

struct a1ipu {
	struct device *dev;
	void __iomem *base;
	int irq;
	struct clk *gate;
	struct miscdevice misc;
	struct proc_dir_entry *proc_dir, *proc;

	spinlock_t lock;		/* the queue, the counters, the pool bitmap */
	struct mutex reset_lock;	/* one recovery or reset at a time */
	struct delayed_work wd;
	struct list_head freel, pending;
	struct a1ipu_rec *recs;
	int nfree, npending, ndone;	/* ndone: all files' results together */
	bool busy;		/* a chain is running */
	bool resetting;
	bool dying;
	unsigned int head_seq;	/* which start of a chain the watchdog is looking at */
	bool wd_armed;		/* the watchdog is queued, for no later than wd_deadline */
	unsigned long wd_deadline;
	int opens;

	unsigned long pool_used[BITS_TO_LONGS(POOL_NGRAN)];
	void *pool;
	dma_addr_t pool_dma;

	struct ipu_scaler_cfg scaler;
	u32 defaults[IPU_NREGS_INFO];

	struct dma_chan *dma;
	struct mutex dma_lock;		/* one memcpy through the DMA channel at a time */

	unsigned long submitted[NDEVS], completed[NDEVS], acquired[NDEVS], failed[NDEVS];
};

static struct a1ipu *ipu_global;

static int dev_index(u32 devid)
{
	return devid == IPU_DEV_FB ? NDEVS - 1 : devid < NDEVS - 1 ? devid : -1;
}

static inline u32 ipu_rd(struct a1ipu *ipu, u32 reg)
{
	return readl(ipu->base + reg);
}

static inline void ipu_wr(struct a1ipu *ipu, u32 reg, u32 val)
{
	writel(val, ipu->base + reg);
}

/* ---- the descriptor pool ----------------------------------------------------- */

static int pool_alloc(struct a1ipu *ipu, int ngran)
{
	unsigned long flags;
	int gran;

	spin_lock_irqsave(&ipu->lock, flags);
	gran = bitmap_find_next_zero_area(ipu->pool_used, POOL_NGRAN, 0, ngran, 0);
	if (gran >= POOL_NGRAN)
		gran = -ENOSPC;
	else
		bitmap_set(ipu->pool_used, gran, ngran);
	spin_unlock_irqrestore(&ipu->lock, flags);
	return gran;
}

/* lock held */
static void pool_free(struct a1ipu *ipu, struct a1ipu_rec *rec)
{
	if (rec->ngran) {
		bitmap_clear(ipu->pool_used, rec->gran, rec->ngran);
		rec->ngran = 0;
	}
}

/* ---- the compressor's pixels ---------------------------------------------------- */

/*
 * The compressor drops sixteen pixels of its source unless their bits are
 * changed (the vendor firmware XORs them and leaves them so). They are
 * changed when the chain is started, not when it is queued, and put back
 * when it is over, but only those that still hold what was written here: a
 * pixel drawn meanwhile stays as drawn. What remains: while the chain runs
 * (milliseconds) the sixteen pixels read as changed to whoever looks.
 */
static const u32 fixup_xor[2] = { 0x8842, 0x01010101 };

static void fixup_apply(struct a1ipu_rec *rec)
{
	struct a1ipu_fixup *fx = &rec->fx;
	int i;

	if (!fx->base || fx->applied)
		return;
	for (i = 0; i < 16; i++) {
		u8 *p = fx->base + i * fx->step;

		if (fx->type == IPU_T_ARGB1555) {
			fx->saved[i] = *(u16 *)p;
			*(u16 *)p ^= fixup_xor[0];
		} else {
			fx->saved[i] = *(u32 *)p;
			*(u32 *)p ^= fixup_xor[1];
		}
	}
	fx->applied = true;
}

static void fixup_undo(struct a1ipu_rec *rec)
{
	struct a1ipu_fixup *fx = &rec->fx;
	int i;

	if (!fx->base || !fx->applied)
		return;
	/* backwards: below 16 lines the step is 0 and the pixels repeat */
	for (i = 15; i >= 0; i--) {
		u8 *p = fx->base + i * fx->step;

		if (fx->type == IPU_T_ARGB1555) {
			if (*(u16 *)p == (u16)(fx->saved[i] ^ fixup_xor[0]))
				*(u16 *)p = fx->saved[i];
		} else if (*(u32 *)p == (fx->saved[i] ^ fixup_xor[1])) {
			*(u32 *)p = fx->saved[i];
		}
	}
	fx->applied = false;
}

/* ---- records and the queue ----------------------------------------------------- */

/* lock held */
static struct a1ipu_rec *rec_get(struct a1ipu *ipu)
{
	struct a1ipu_rec *rec;

	if (list_empty(&ipu->freel))
		return NULL;
	rec = list_first_entry(&ipu->freel, struct a1ipu_rec, node);
	list_del_init(&rec->node);
	ipu->nfree--;
	rec->started = false;
	rec->retries = 0;
	rec->state = REC_QUEUED;
	rec->ngran = 0;
	rec->owner = NULL;
	memset(&rec->fx, 0, sizeof(rec->fx));
	return rec;
}

/* lock held, rec on no list */
static void rec_put(struct a1ipu *ipu, struct a1ipu_rec *rec)
{
	pool_free(ipu, rec);
	rec->state = REC_FREE;
	list_add_tail(&rec->node, &ipu->freel);
	ipu->nfree++;
}

static unsigned long wd_jiffies(const struct a1ipu_rec *rec)
{
	return msecs_to_jiffies(rec->job.devid == IPU_DEV_FB ? WD_MS_FB : WD_MS_USER);
}

/*
 * lock held: have the watchdog look at the head no later than the deadline. One
 * that is already queued for an earlier time stays: it re-arms itself for a
 * younger head, so a chain costs no timer operation of its own.
 */
static void wd_arm(struct a1ipu *ipu, unsigned long deadline)
{
	if (ipu->wd_armed && time_before_eq(ipu->wd_deadline, deadline))
		return;
	ipu->wd_armed = true;
	ipu->wd_deadline = deadline;
	mod_delayed_work(system_percpu_wq, &ipu->wd, max_t(long, deadline - jiffies, 0));
}

/* lock held: start the first queued chain if the hardware is idle */
static void start_head(struct a1ipu *ipu)
{
	struct a1ipu_rec *rec;

	if (ipu->busy || ipu->resetting || ipu->dying || list_empty(&ipu->pending))
		return;
	rec = list_first_entry(&ipu->pending, struct a1ipu_rec, node);
	rec->started = true;
	rec->started_at = jiffies;
	ipu->busy = true;
	ipu->head_seq++;
	fixup_apply(rec);
	ipu_wr(ipu, IPU_CHAIN_ADDR, rec->hw);
	ipu_wr(ipu, IPU_CHAIN_GO, 1);
	wd_arm(ipu, rec->started_at + wd_jiffies(rec));
}

/* lock held: the head job is over, ok or not */
static void finish_head(struct a1ipu *ipu, bool ok)
{
	struct a1ipu_rec *rec;
	int di;

	rec = list_first_entry(&ipu->pending, struct a1ipu_rec, node);
	list_del_init(&rec->node);
	ipu->npending--;
	ipu->busy = false;
	fixup_undo(rec);
	di = dev_index(rec->job.devid);
	if (ok) {
		if (di >= 0)
			ipu->completed[di]++;
	} else {
		rec->job.failed = 1;
		if (di >= 0)
			ipu->failed[di]++;
	}
	pool_free(ipu, rec);
	rec->state = REC_DONE;
	if (rec->job.devid == IPU_DEV_FB) {
		int i;

		if (ok)
			for (i = 0; i < 9; i++)
				rec->res[i] = ipu_rd(ipu, IIP_CP_RESULT + 4 * i);
		complete(&rec->comp);
	} else if (rec->owner) {
		struct a1ipu_file *f = rec->owner;

		f->npending--;
		list_add_tail(&rec->node, &f->done);
		f->ndone++;
		ipu->ndone++;
		wake_up(&f->wq);
	} else {
		rec_put(ipu, rec);	/* its opener has gone */
	}
	start_head(ipu);
}

static irqreturn_t ipu_irq(int irq, void *data)
{
	struct a1ipu *ipu = data;
	u32 st, iip, err;

	spin_lock(&ipu->lock);
	st = ipu_rd(ipu, IPU_STATUS);
	iip = ipu_rd(ipu, IIP_STATUS);
	if (!st && !iip) {
		spin_unlock(&ipu->lock);
		return IRQ_NONE;
	}
	ipu_wr(ipu, IPU_STATUS_CLR, st);
	ipu_wr(ipu, IIP_STATUS_CLR, iip);
	/* bit 0 of STATUS is the end of a chain; the other interrupts are its descriptors */
	if ((st & IPU_STATUS_DONE) && ipu->busy && !ipu->resetting)
		finish_head(ipu, true);
	spin_unlock(&ipu->lock);

	/* the errors only show in the log: the watchdog deals with the job */
	err = iip & (IIP_ERR_TRY | IIP_ERR_TIMEOUT | IIP_ERR_COMPRESS);
	if (err)
		dev_err_ratelimited(ipu->dev, "error status 0x%x (compress %d timeout %d try %d)\n",
				    iip, !!(err & IIP_ERR_COMPRESS), !!(err & IIP_ERR_TIMEOUT),
				    !!(err & IIP_ERR_TRY));

	return IRQ_HANDLED;
}

/*
 * Reset the block. reset_lock held, ipu->resetting is set here and left set:
 * the caller clears it, under the lock, when it has decided what happens to
 * the head job. The stop condition of the poll is the vendor's (either of the
 * two registers reads 0), which is what the silicon is known to do.
 */
static int ipu_reset_block(struct a1ipu *ipu)
{
	unsigned long flags;
	int n;

	spin_lock_irqsave(&ipu->lock, flags);
	ipu->resetting = true;
	ipu_wr(ipu, IIP_RESET, 1);
	ipu_wr(ipu, IPU_RESET, 1);
	spin_unlock_irqrestore(&ipu->lock, flags);

	for (n = 0; n < RESET_POLLS; n++) {
		if (!ipu_rd(ipu, IPU_RESET) || !ipu_rd(ipu, IIP_RESET))
			break;
		msleep(2);
	}
	ipu_wr(ipu, IPU_STATUS_MASK, 0);
	ipu_wr(ipu, IIP_MASK, 0);
	spin_lock_irqsave(&ipu->lock, flags);
	ipu_wr(ipu, IPU_STATUS_CLR, ipu_rd(ipu, IPU_STATUS));
	ipu_wr(ipu, IIP_STATUS_CLR, ipu_rd(ipu, IIP_STATUS));
	spin_unlock_irqrestore(&ipu->lock, flags);
	if (n == RESET_POLLS) {
		dev_err(ipu->dev, "the block does not come out of reset\n");
		return -ETIMEDOUT;
	}
	return 0;
}

/*
 * The head chain has run for longer than it may. Reset the block and run it
 * once more; if it hangs again, drop it. Only the head is ever touched: the
 * chains behind it have not started.
 */
static void ipu_watchdog(struct work_struct *work)
{
	struct a1ipu *ipu = container_of(work, struct a1ipu, wd.work);
	struct a1ipu_rec *head;
	unsigned long flags;
	unsigned int seq;

	mutex_lock(&ipu->reset_lock);
	spin_lock_irqsave(&ipu->lock, flags);
	ipu->wd_armed = false;
	if (!ipu->busy || ipu->resetting || ipu->dying || list_empty(&ipu->pending)) {
		spin_unlock_irqrestore(&ipu->lock, flags);
		goto out;
	}
	head = list_first_entry(&ipu->pending, struct a1ipu_rec, node);
	if (time_before(jiffies, head->started_at + wd_jiffies(head))) {
		/* a younger chain than the one this was armed for */
		wd_arm(ipu, head->started_at + wd_jiffies(head));
		spin_unlock_irqrestore(&ipu->lock, flags);
		goto out;
	}
	seq = ipu->head_seq;
	ipu->resetting = true;
	spin_unlock_irqrestore(&ipu->lock, flags);

	dev_err(ipu->dev, "chain 0x%08x did not finish in %u ms%s\n", head->hw,
		jiffies_to_msecs(wd_jiffies(head)),
		head->retries ? ", dropping it" : ", running it again");
	ipu_reset_block(ipu);

	spin_lock_irqsave(&ipu->lock, flags);
	ipu->busy = false;
	ipu->resetting = false;
	if (!list_empty(&ipu->pending) && ipu->head_seq == seq &&
	    list_first_entry(&ipu->pending, struct a1ipu_rec, node) == head && head->retries++) {
		finish_head(ipu, false);
	} else {
		/* first time, or the head got through before the reset: what is first goes again */
		if (!list_empty(&ipu->pending))
			list_first_entry(&ipu->pending, struct a1ipu_rec, node)->started = false;
		start_head(ipu);
	}
	spin_unlock_irqrestore(&ipu->lock, flags);
out:
	mutex_unlock(&ipu->reset_lock);
}

/* ---- /dev/ipu ----------------------------------------------------------------------- */

/* the table for one axis: the first whose upper bound is above src * 10 / dst */
static u32 scaler_table(struct a1ipu *ipu, u32 src, u32 dst)
{
	u32 ratio = src * 10 / dst, i = 0;

	while (i + 1 < ipu->scaler.count && ipu->scaler.thr[i + 1] <= ratio)
		i++;
	return ipu->scaler.table + i * IPU_SCALER_SLOT;
}

static int ipu_open(struct inode *inode, struct file *file)
{
	struct a1ipu *ipu = ipu_global;
	struct a1ipu_file *f;
	unsigned long flags;
	bool first;
	int ret = 0;

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	INIT_LIST_HEAD(&f->done);
	init_waitqueue_head(&f->wq);

	mutex_lock(&ipu->reset_lock);
	spin_lock_irqsave(&ipu->lock, flags);
	first = !ipu->opens++;
	if (first) {
		memset(ipu->submitted, 0, sizeof(ipu->submitted));
		memset(ipu->completed, 0, sizeof(ipu->completed));
		memset(ipu->acquired, 0, sizeof(ipu->acquired));
		memset(ipu->failed, 0, sizeof(ipu->failed));
	}
	/* the first open starts from a clean block, unless a job (the frame buffer's) runs */
	first = first && !ipu->busy && list_empty(&ipu->pending);
	if (first)
		ipu->resetting = true;
	spin_unlock_irqrestore(&ipu->lock, flags);
	if (first) {
		ret = ipu_reset_block(ipu);
		spin_lock_irqsave(&ipu->lock, flags);
		ipu->resetting = false;
		if (ret)
			ipu->opens--;
		/* a frame buffer job queued during the reset must not wait for the next one */
		start_head(ipu);
		spin_unlock_irqrestore(&ipu->lock, flags);
	}
	mutex_unlock(&ipu->reset_lock);
	if (ret) {
		kfree(f);
		return ret;
	}
	file->private_data = f;
	return 0;
}

/*
 * What a closed file leaves: its results are dropped, its chains that have
 * not started are taken off the queue, and the one that is running is let
 * finish (the watchdog covers it) with nobody to hand the result to.
 */
static int ipu_release(struct inode *inode, struct file *file)
{
	struct a1ipu_file *f = file->private_data;
	struct a1ipu *ipu = ipu_global;
	struct a1ipu_rec *rec, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&ipu->lock, flags);
	list_for_each_entry_safe(rec, tmp, &f->done, node) {
		list_del_init(&rec->node);
		ipu->ndone--;
		rec_put(ipu, rec);
	}
	list_for_each_entry_safe(rec, tmp, &ipu->pending, node) {
		if (rec->owner != f)
			continue;
		if (rec->started) {
			rec->owner = NULL;
			continue;
		}
		list_del_init(&rec->node);
		ipu->npending--;
		rec_put(ipu, rec);
	}
	if (ipu->opens)
		ipu->opens--;
	spin_unlock_irqrestore(&ipu->lock, flags);
	kfree(f);
	return 0;
}

/*
 * Wait for a result of this file's. There is no timeout here: how long a
 * chain may run is the watchdog's business, and it ends every chain, one way
 * or the other. With nothing of this file's outstanding the answer is 0.
 */
static long ipu_listen(struct a1ipu_file *f, struct a1ipu *ipu, u32 __user *arg)
{
	unsigned long flags;
	u32 count;

	for (;;) {
		long r;

		spin_lock_irqsave(&ipu->lock, flags);
		count = f->ndone;
		if (!count && !f->npending)
			break;
		spin_unlock_irqrestore(&ipu->lock, flags);
		if (count)
			goto out;
		r = wait_event_interruptible(f->wq,
					     READ_ONCE(f->ndone) > 0 || !READ_ONCE(f->npending));
		if (r)
			return -ERESTARTSYS;
	}
	spin_unlock_irqrestore(&ipu->lock, flags);
out:
	return put_user(count, arg) ? -EFAULT : 0;
}

static long ipu_submit(struct a1ipu *ipu, struct a1ipu_file *f, struct ipu_job __user *arg)
{
	struct a1ipu_rec *rec;
	struct ipu_job job;
	unsigned long flags;
	int di;

	if (copy_from_user(&job, arg, sizeof(job)))
		return -EFAULT;
	di = dev_index(job.devid);
	if (di < 0 || job.devid == IPU_DEV_FB)
		return -EINVAL;

	spin_lock_irqsave(&ipu->lock, flags);
	/* one file does not get all of the records, and the frame buffer always gets some */
	if (ipu->dying || f->npending + f->ndone >= NREC_PER_FILE ||
	    ipu->nfree <= NREC_FB_RESERVE) {
		spin_unlock_irqrestore(&ipu->lock, flags);
		return ipu->dying ? -ENODEV : -EBUSY;
	}
	rec = rec_get(ipu);
	job.failed = 0;
	rec->job = job;
	rec->hw = job.chain;
	rec->owner = f;
	list_add_tail(&rec->node, &ipu->pending);
	ipu->npending++;
	f->npending++;
	ipu->submitted[di]++;
	start_head(ipu);
	spin_unlock_irqrestore(&ipu->lock, flags);
	return 0;
}

static long ipu_get_result(struct a1ipu *ipu, struct a1ipu_file *f, struct ipu_job __user *arg)
{
	struct a1ipu_rec *rec;
	struct ipu_job job;
	unsigned long flags;
	int di;

	if (copy_from_user(&job, arg, sizeof(job)))
		return -EFAULT;
	spin_lock_irqsave(&ipu->lock, flags);
	if (list_empty(&f->done)) {
		spin_unlock_irqrestore(&ipu->lock, flags);
		return -ENOENT;
	}
	rec = list_first_entry(&f->done, struct a1ipu_rec, node);
	list_del_init(&rec->node);
	f->ndone--;
	ipu->ndone--;
	job = rec->job;
	di = dev_index(job.devid);
	if (di >= 0)
		ipu->acquired[di]++;
	rec_put(ipu, rec);
	spin_unlock_irqrestore(&ipu->lock, flags);
	return copy_to_user(arg, &job, sizeof(job)) ? -EFAULT : 0;
}

static long ipu_set_scaler(struct a1ipu *ipu, const void __user *arg)
{
	struct ipu_scaler_cfg cfg;
	unsigned long flags;

	if (copy_from_user(&cfg, arg, sizeof(cfg)))
		return -EFAULT;
	if (!cfg.count || cfg.count > IPU_NSCALER_MAX || (cfg.table & 3))
		return -EINVAL;
	spin_lock_irqsave(&ipu->lock, flags);
	ipu->scaler = cfg;
	spin_unlock_irqrestore(&ipu->lock, flags);
	return 0;
}

static void dma_copy_done(void *data)
{
	complete(data);
}

static long ipu_dma_copy(struct a1ipu *ipu, const void __user *arg)
{
	struct dma_async_tx_descriptor *tx;
	struct ipu_dma_copy c;
	DECLARE_COMPLETION_ONSTACK(done);
	dma_cap_mask_t mask;
	long ret = 0;

	if (copy_from_user(&c, arg, sizeof(c)))
		return -EFAULT;
	if (!c.len)
		return 0;

	mutex_lock(&ipu->dma_lock);
	if (!ipu->dma) {
		dma_cap_zero(mask);
		dma_cap_set(DMA_MEMCPY, mask);
		ipu->dma = dma_request_channel(mask, NULL, NULL);
		if (!ipu->dma) {
			mutex_unlock(&ipu->dma_lock);
			dev_err_ratelimited(ipu->dev, "no memcpy dma channel\n");
			return -ENODEV;
		}
	}
	tx = dmaengine_prep_dma_memcpy(ipu->dma, c.dst, c.src, c.len,
				       DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!tx) {
		mutex_unlock(&ipu->dma_lock);
		return -EIO;
	}
	tx->callback = dma_copy_done;
	tx->callback_param = &done;
	dmaengine_submit(tx);
	dma_async_issue_pending(ipu->dma);
	if (!wait_for_completion_timeout(&done, msecs_to_jiffies(5000))) {
		dmaengine_terminate_sync(ipu->dma);
		ret = -ETIMEDOUT;
	}
	mutex_unlock(&ipu->dma_lock);
	return ret;
}

static long ipu_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct a1ipu_file *f = file->private_data;
	struct a1ipu *ipu = ipu_global;
	void __user *p = (void __user *)arg;

	switch (cmd) {
	case IPU_IOC_LISTEN:
		return ipu_listen(f, ipu, p);
	case IPU_IOC_GET_RESULT:
		return ipu_get_result(ipu, f, p);
	case IPU_IOC_SUBMIT:
		return ipu_submit(ipu, f, p);
	case IPU_IOC_GET_INFO: {
		struct ipu_info info = { .count = IPU_NREGS_INFO };

		memcpy(info.regs, ipu->defaults, sizeof(info.regs));
		return copy_to_user(p, &info, sizeof(info)) ? -EFAULT : 0;
	}
	case IPU_IOC_SET_SCALER:
		return ipu_set_scaler(ipu, p);
	case IPU_IOC_DMA_COPY:
		return ipu_dma_copy(ipu, p);
	}
	return -ENOTTY;
}

static const struct file_operations ipu_fops = {
	.owner = THIS_MODULE,
	.open = ipu_open,
	.release = ipu_release,
	.unlocked_ioctl = ipu_ioctl,
};

/* ---- the frame buffer's jobs ------------------------------------------------------ */

/* the frame buffer module's pixel format numbers: 4 byte orders 0-11, 2 byte orders 12-23 */
static int fb_format(u32 f, u32 *type, u32 *order)
{
	static const u8 orders[12] = { 0, 1, 3, 2, 5, 4, 6, 7, 9, 8, 11, 10 };

	if (f >= 24)
		return -EINVAL;
	*type = f < 12 ? IPU_T_ARGB8888 : IPU_T_ARGB1555;
	*order = orders[f % 12];
	return 0;
}

struct desc {
	u32 w[DESC_HDR_WORDS + NODE_MAX_WORDS];
	int n;			/* payload words */
};

static void desc_cmd(struct desc *d, u32 reg, int cnt, const u32 *v)
{
	int i;

	d->w[DESC_HDR_WORDS + d->n++] = DESC_CMD(reg, cnt);
	for (i = 0; i < cnt; i++)
		d->w[DESC_HDR_WORDS + d->n++] = v[i];
}

static u32 tab_for(struct a1ipu *ipu, u32 src, u32 dst, bool same)
{
	return same ? 0 : scaler_table(ipu, src, dst);
}

/*
 * One job for the frame buffer: copy or scale src to dst, or compress it
 * into the four planes at dst. mode[0] is the compress flag, mode[1..4] the
 * size of each plane in 256-byte units, and the nine result words of a
 * compress job are returned at mode[10..18]. Returns 0 or a negative errno.
 */
int ipu_start_job(struct a1_ipu_buf *src, struct a1_ipu_buf *dst, u32 *mode)
{
	struct a1ipu *ipu = ipu_global;
	u32 stype, sorder, dtype, dorder;
	bool compress = mode[0], same;
	struct a1ipu_rec *rec;
	struct desc d = { };
	unsigned long flags;
	u32 v[8];
	int gran, ngran, ret = 0;
	u64 need;

	if (!ipu)
		return -ENODEV;
	if (fb_format(src->format, &stype, &sorder) || fb_format(dst->format, &dtype, &dorder))
		return -EINVAL;
	if (!src->width || !src->height || !dst->width || !dst->height ||
	    src->width > 4095 || src->height > 4095 || dst->width > 4095 || dst->height > 4095 ||
	    src->stride > 32767 || dst->stride > 32767 ||
	    src->stride < src->width * (stype == IPU_T_ARGB8888 ? 4 : 2) ||
	    dst->stride < dst->width * (dtype == IPU_T_ARGB8888 ? 4 : 2))
		return -EINVAL;

	/* the output must fit its buffer, which the vendor firmware never looked at */
	if (compress)
		need = ((u64)mode[1] + mode[2] + mode[3] + mode[4]) * 256;
	else
		need = (u64)dst->stride * dst->height;
	if (need > dst->size) {
		dev_err_ratelimited(ipu->dev, "output needs %llu bytes, the buffer has %u\n",
				    need, dst->size);
		return -ENOSPC;
	}

	same = src->width == dst->width && src->height == dst->height;
	if (!same && !ipu->scaler.count) {
		dev_err_once(ipu->dev, "scaling needs the coefficient tables libimp loads\n");
		return -ENODEV;
	}

	v[0] = 1;
	desc_cmd(&d, IIP_JOBRST, 1, v);
	v[0] = src->width << 16 | src->height;
	v[1] = src->phys;
	v[2] = 0;
	v[3] = src->stride;
	v[4] = sorder << 20 | stype << 16 | 0x800000ff;
	v[5] = (same && !compress) ? 0 : 0x100;
	v[6] = 0;
	desc_cmd(&d, IIP_FG, 7, v);
	if (!compress) {
		v[0] = dst->width << 16 | dst->height;
		v[1] = dst->phys;
		v[2] = 0;
		v[3] = dst->stride;
		v[4] = dorder << 20 | dtype << 16 | (same ? 0x840000ff : 0x800080ff);
		desc_cmd(&d, IIP_OT, 5, v);
	}
	if (!same) {
		v[0] = 0x11;
		v[1] = (src->width << 14) / dst->width;
		v[2] = (src->height << 14) / dst->height;
		v[3] = 0;
		v[4] = 0x8080;
		v[5] = 0;
		desc_cmd(&d, IIP_SCALER, 6, v);
	}
	if (compress) {
		v[0] = dst->width << 16 | dst->height;
		v[1] = (mode[0] & 1) << 31 | (dtype == IPU_T_ARGB1555 ? 0x20000 : 0) | 0x80ff;
		desc_cmd(&d, IIP_CP, 2, v);
		v[0] = dst->phys;
		v[1] = v[0] + mode[1] * 256;
		v[2] = v[1] + mode[2] * 256;
		v[3] = v[2] + mode[3] * 256;
		v[4] = mode[1];
		v[5] = mode[2];
		v[6] = mode[3];
		v[7] = mode[4];
		desc_cmd(&d, IIP_CP_ADDR, 8, v);
	}
	v[0] = 1;
	desc_cmd(&d, IIP_KICK, 1, v);

	d.w[0] = (same ? 0xd : 0xe | DESC_SCALER_EN) | (compress && !same ? 0xf : 0) |
		 (u32)d.n << 16;
	d.w[1] = DESC_NEXT_NONE;
	d.w[2] = tab_for(ipu, src->width, dst->width, same);
	d.w[3] = tab_for(ipu, src->height, dst->height, same);

	ngran = DIV_ROUND_UP((DESC_HDR_WORDS + d.n) * 4, POOL_GRAN);
	gran = pool_alloc(ipu, ngran);
	if (gran < 0)
		return -EBUSY;
	memcpy(ipu->pool + gran * POOL_GRAN, d.w, (DESC_HDR_WORDS + d.n) * 4);

	spin_lock_irqsave(&ipu->lock, flags);
	rec = ipu->dying ? NULL : rec_get(ipu);
	if (!rec) {
		bitmap_clear(ipu->pool_used, gran, ngran);
		spin_unlock_irqrestore(&ipu->lock, flags);
		return -EBUSY;
	}
	rec->gran = gran;
	rec->ngran = ngran;
	rec->hw = ipu->pool_dma + gran * POOL_GRAN;
	memset(&rec->job, 0, sizeof(rec->job));
	rec->job.devid = IPU_DEV_FB;
	rec->job.chain = rec->hw;
	rec->job.size = (DESC_HDR_WORDS + d.n) * 4;
	reinit_completion(&rec->comp);
	if (compress) {
		rec->fx.base = (u8 *)(unsigned long)src->virt;
		rec->fx.step = src->width * (stype == IPU_T_ARGB1555 ? 2 : 4) * (src->height >> 4);
		rec->fx.type = stype;
	}
	list_add_tail(&rec->node, &ipu->pending);
	ipu->npending++;
	ipu->submitted[NDEVS - 1]++;
	start_head(ipu);
	spin_unlock_irqrestore(&ipu->lock, flags);

	/* every chain ends, finished or dropped by the watchdog */
	wait_for_completion(&rec->comp);

	spin_lock_irqsave(&ipu->lock, flags);
	ipu->acquired[NDEVS - 1]++;
	if (rec->job.failed)
		ret = -ETIMEDOUT;
	else if (compress)
		memcpy(&mode[10], rec->res, sizeof(rec->res));
	rec_put(ipu, rec);
	spin_unlock_irqrestore(&ipu->lock, flags);
	return ret;
}
EXPORT_SYMBOL(ipu_start_job);

/* ---- /proc/jz/ipu/ipu_info ------------------------------------------------------------ */

static int ipu_info_show(struct seq_file *m, void *v)
{
	struct a1ipu *ipu = m->private;
	static const char * const names[NDEVS] = { "TDE", "VDEC", "JPEG", "REGION", "FB" };
	static const char * const row[4] = { " Submission Tasks   :", " Completed Tasks    :",
					     " Acquired Tasks     :", " Failed Tasks       :" };
	unsigned long flags;
	unsigned long s[4][NDEVS];
	int nfree, npend, ndone, i, k;

	spin_lock_irqsave(&ipu->lock, flags);
	memcpy(s[0], ipu->submitted, sizeof(s[0]));
	memcpy(s[1], ipu->completed, sizeof(s[1]));
	memcpy(s[2], ipu->acquired, sizeof(s[2]));
	memcpy(s[3], ipu->failed, sizeof(s[3]));
	nfree = ipu->nfree;
	npend = ipu->npending;
	ndone = ipu->ndone;
	spin_unlock_irqrestore(&ipu->lock, flags);

	seq_puts(m, " --------------------------------------------------------------------------------------\n");
	seq_puts(m, " Software Version   : open\n");
	seq_printf(m, " Buffer Count       : %d\n", nfree);
	seq_printf(m, " Queue Count        : %d\n", npend);
	seq_printf(m, " Done Count         : %d\n", ndone);
	seq_printf(m, " IPU Describe Paddr : 0x%08x\n", ipu_rd(ipu, IPU_CHAIN_ADDR));
	seq_printf(m, " Scaler Tables      : %u at 0x%08x, bounds", ipu->scaler.count,
		   ipu->scaler.table);
	for (i = 1; i < min_t(u32, ipu->scaler.count, IPU_NSCALER_MAX); i++)
		seq_printf(m, " %u", ipu->scaler.thr[i]);
	seq_putc(m, '\n');
	for (k = 0; k < 4; k++) {
		unsigned long total = 0;

		for (i = 0; i < NDEVS; i++)
			total += s[k][i];
		seq_printf(m, "%s%10s", row[k], "Total");
		for (i = 0; i < NDEVS; i++)
			seq_printf(m, " %10s", names[i]);
		seq_printf(m, "\n                     %10lu", total);
		for (i = 0; i < NDEVS; i++)
			seq_printf(m, " %10lu", s[k][i]);
		seq_putc(m, '\n');
	}
	seq_puts(m, " --------------------------------------------------------------------------------------\n");
	return 0;
}

static struct proc_dir_entry *jz_proc_dir(const char *name)
{
	char path[32];
	struct path p;

	if (kern_path("/proc/jz", 0, &p)) {
		if (!proc_mkdir("jz", NULL))
			return NULL;
	} else {
		path_put(&p);
	}
	snprintf(path, sizeof(path), "jz/%s", name);
	return proc_mkdir(path, NULL);
}

/* ---- the platform driver --------------------------------------------------------------- */

static void ipu_set_parent(struct device *dev)
{
	struct clk *mux, *parent;
	int i;

	for (i = 0; i < ARRAY_SIZE(pclk_names); i++)
		if (!strcmp(pclk_name, pclk_names[i]))
			break;
	if (i == ARRAY_SIZE(pclk_names)) {
		dev_warn(dev, "%s is not a parent clock of the IPU, leaving it\n", pclk_name);
		return;
	}
	mux = devm_clk_get(dev, "mux_ipu");
	parent = devm_clk_get(dev, pclk_name);
	if (IS_ERR(mux) || IS_ERR(parent)) {
		dev_warn(dev, "no clock %s or mux_ipu, leaving the parent as it is\n", pclk_name);
		return;
	}
	if (clk_set_parent(mux, parent))
		dev_warn(dev, "the parent clock could not be changed to %s\n", pclk_name);
}

static int ipu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct a1ipu *ipu;
	struct clk *div;
	int i, ret;

	ipu = devm_kzalloc(dev, sizeof(*ipu), GFP_KERNEL);
	if (!ipu)
		return -ENOMEM;
	ipu->recs = devm_kcalloc(dev, NREC, sizeof(*ipu->recs), GFP_KERNEL);
	if (!ipu->recs)
		return -ENOMEM;
	ipu->dev = dev;
	spin_lock_init(&ipu->lock);
	mutex_init(&ipu->reset_lock);
	mutex_init(&ipu->dma_lock);
	INIT_DELAYED_WORK(&ipu->wd, ipu_watchdog);
	INIT_LIST_HEAD(&ipu->freel);
	INIT_LIST_HEAD(&ipu->pending);
	for (i = 0; i < NREC; i++) {
		init_completion(&ipu->recs[i].comp);
		INIT_LIST_HEAD(&ipu->recs[i].node);
		list_add_tail(&ipu->recs[i].node, &ipu->freel);
		ipu->nfree++;
	}

	ipu->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ipu->base))
		return PTR_ERR(ipu->base);
	ipu->irq = platform_get_irq(pdev, 0);
	if (ipu->irq < 0)
		return ipu->irq;

	ipu_set_parent(dev);
	div = devm_clk_get(dev, "div_ipu");
	if (IS_ERR(div))
		return dev_err_probe(dev, PTR_ERR(div), "no div_ipu clock\n");
	ret = clk_set_rate(div, max(ipu_clk, IPU_CLK_MIN));
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot set the clock to %d Hz\n", ipu_clk);
	ipu->gate = devm_clk_get(dev, "gate_ipu");
	if (IS_ERR(ipu->gate))
		return dev_err_probe(dev, PTR_ERR(ipu->gate), "no gate_ipu clock\n");
	ret = clk_prepare_enable(ipu->gate);
	if (ret)
		return ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_clk;
	ipu->pool = dma_alloc_coherent(dev, POOL_SIZE, &ipu->pool_dma, GFP_KERNEL);
	if (!ipu->pool) {
		ret = -ENOMEM;
		goto err_clk;
	}

	ipu_wr(ipu, IPU_STATUS_MASK, 0);
	ipu_wr(ipu, IIP_MASK, 0);
	ipu_global = ipu;
	mutex_lock(&ipu->reset_lock);
	ret = ipu_reset_block(ipu);
	ipu->resetting = false;
	mutex_unlock(&ipu->reset_lock);
	if (ret)
		goto err_pool;
	for (i = 0; i < IPU_NREGS_INFO; i++)
		ipu->defaults[i] = ipu_rd(ipu, IIP_BASE + 4 * i);

	ret = devm_request_irq(dev, ipu->irq, ipu_irq, IRQF_SHARED, "ipu", ipu);
	if (ret) {
		dev_err(dev, "cannot get interrupt %d\n", ipu->irq);
		goto err_pool;
	}

	ipu->misc.minor = MISC_DYNAMIC_MINOR;
	ipu->misc.name = "ipu";
	ipu->misc.fops = &ipu_fops;
	ret = misc_register(&ipu->misc);
	if (ret)
		goto err_pool;

	ipu->proc_dir = jz_proc_dir("ipu");
	if (ipu->proc_dir)
		ipu->proc = proc_create_single_data("ipu_info", 0444, ipu->proc_dir,
						    ipu_info_show, ipu);
	if (!ipu->proc)
		dev_warn(dev, "no /proc/jz/ipu/ipu_info\n");
	platform_set_drvdata(pdev, ipu);
	dev_info(dev, "ready, %lu Hz\n", clk_get_rate(div));
	return 0;

err_pool:
	ipu_global = NULL;
	dma_free_coherent(dev, POOL_SIZE, ipu->pool, ipu->pool_dma);
err_clk:
	clk_disable_unprepare(ipu->gate);
	return ret;
}

/*
 * Stop the block before anything it reads or writes goes away: no new work,
 * the watchdog stopped, a reset (which takes a running chain with it), the
 * interrupt gone, and only then the pool.
 */
static void ipu_remove(struct platform_device *pdev)
{
	struct a1ipu *ipu = platform_get_drvdata(pdev);
	struct a1ipu_rec *rec, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&ipu->lock, flags);
	ipu->dying = true;
	spin_unlock_irqrestore(&ipu->lock, flags);
	misc_deregister(&ipu->misc);
	cancel_delayed_work_sync(&ipu->wd);
	mutex_lock(&ipu->reset_lock);
	ipu_reset_block(ipu);
	spin_lock_irqsave(&ipu->lock, flags);
	ipu->busy = false;
	/* the frame buffer module cannot be loaded without this one, so nobody is left waiting */
	list_for_each_entry_safe(rec, tmp, &ipu->pending, node) {
		list_del_init(&rec->node);
		ipu->npending--;
		rec->job.failed = 1;
		if (rec->job.devid == IPU_DEV_FB)
			complete(&rec->comp);
	}
	spin_unlock_irqrestore(&ipu->lock, flags);
	mutex_unlock(&ipu->reset_lock);
	devm_free_irq(&pdev->dev, ipu->irq, ipu);

	if (ipu->proc)
		remove_proc_entry("ipu_info", ipu->proc_dir);
	if (ipu->proc_dir)
		remove_proc_entry("jz/ipu", NULL);
	ipu_global = NULL;
	if (ipu->dma)
		dma_release_channel(ipu->dma);
	dma_free_coherent(ipu->dev, POOL_SIZE, ipu->pool, ipu->pool_dma);
	clk_disable_unprepare(ipu->gate);
}

static const struct of_device_id ipu_of_match[] = {
	{ .compatible = "ingenic,a1-ipu" },
	{ }
};
MODULE_DEVICE_TABLE(of, ipu_of_match);

static struct platform_driver ipu_driver = {
	.probe = ipu_probe,
	.remove = ipu_remove,
	.driver = {
		.name = "ipu",
		.of_match_table = ipu_of_match,
		/* the file operations use ipu_global: no unbind behind an open file */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(ipu_driver);

MODULE_DESCRIPTION("A1 IPU: /dev/ipu for libimp and ipu_start_job() for the frame buffer");
MODULE_LICENSE("GPL");
