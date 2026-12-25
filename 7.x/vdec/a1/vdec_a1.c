// SPDX-License-Identifier: GPL-2.0
/*
 * A1 video decoder (VeriSilicon VC8000D behind its VCMD command sequencer) for
 * libimp, /dev/vdec
 *
 * The user interface, the command words and the way the sequencer is driven
 * are those of VeriSilicon's hantrodec/hantro_vcmd driver, which is available
 * under the MIT license or the GPL (T-Head's release of it:
 * https://github.com/revyos/vpu-vc8000d-kernel, linux/subsys_driver). The
 * parts taken from there:
 *
 * Copyright (c) 2014 - 2021 VERISILICON
 *
 * libimp fills command buffers (writes to the decoder's registers, a stall
 * until the picture is done, copies of status registers to memory) and hands
 * them over; the sequencer runs them one after another. A buffer ends in a
 * jump to the next one. While there is none the sequencer stays parked at that
 * jump, and reads it again when the count of ready buffers is raised.
 */

#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

/* vpu_work_lock(): the JPEG encoder and the decoder never run at the same time */
#include "../../rmem/rmem_cache.h"
#include "../../vpu/a1/soc_vpu_a1.h"
#include "vdec_a1_rec.h"

/* the blocks of the decoder, offsets in its register space */
#define VDEC_VCMD		0x0000
#define VDEC_VCMD_SIZE		0x6c
#define VDEC_CORE		0x1000
#define VDEC_CORE_SIZE		0xc00
#define VDEC_CACHE		0x2000
#define VDEC_CACHE_SIZE		0x400

#define VCMD_ID			0x00
#define VCMD_ID_MASK		0xffff0000
#define VCMD_ID_VALUE		0x43420000
#define VCMD_ID_1_0_C		0x43421001	/* the last one without buffer ids */
#define VCMD_CMD		0x10
#define VCMD_STATE		0x3c
#define VCMD_STATE_MASK		0x7
#define VCMD_STATE_PARKED	3		/* at a jump that it can't take yet */
#define VCMD_CTRL		0x40
#define VCMD_CTRL_START		BIT(0)
#define VCMD_CTRL_RESET_ALL	BIT(1)
#define VCMD_CTRL_OUT_CLK_ON	BIT(5)
#define VCMD_INT		0x44
#define VCMD_INT_ENDCMD		BIT(0)
#define VCMD_INT_BUSERR		BIT(1)
#define VCMD_INT_TIMEOUT	BIT(2)
#define VCMD_INT_CMDERR		BIT(3)
#define VCMD_INT_ABORT		BIT(4)
#define VCMD_INT_RESET		BIT(5)
#define VCMD_INT_JUMP		BIT(6)		/* parked at a jump, or asked for by one */
#define VCMD_INT_ERRORS		GENMASK(5, 0)
#define VCMD_INT_EN		0x48
#define VCMD_INT_ALL		GENMASK(7, 0)
#define VCMD_TIMEOUT		0x4c
#define VCMD_TIMEOUT_VALUE	(BIT(31) | 500000000)
#define VCMD_ADDR		0x50
#define VCMD_ADDR_MSB		0x54
#define VCMD_LEN		0x58
#define VCMD_AXI		0x5c
#define VCMD_AXI_BURST_16	(0x10 << 16)
#define VCMD_READY_COUNT	0x60
#define VCMD_EXT_INT_GATE	0x64
#define VCMD_BUF_ID		0x68
#define VCMD_REGS		(VDEC_VCMD_SIZE / 4)

#define CORE_CTRL		0x004
#define CORE_CTRL_E		BIT(0)
#define CORE_CTRL_IRQ_DIS	BIT(4)
#define CORE_CTRL_ABORT		BIT(5)
#define CORE_BUILD_ID		0x4d4

#define CACHE_SHAPER_E		0x020
#define CACHE_E			0x204

#define CMD_RREG(n, reg)	(0x16U << 27 | (n) << 16 | (reg))
#define CMD_WREG		(0x01U << 27)
#define CMD_JMP			(0x19U << 27)
#define CMD_JMP_READY		BIT(26)
#define CMD_OP_MASK		GENMASK(31, 27)

/*
 * The first four words of a buffer and the last eight. The first command
 * copies the running buffer's id to memory, the last two copy all sequencer
 * registers to memory and jump.
 */
#define HEAD_WORDS		4
#define TAIL_WORDS		8
#define BUF_SIZE		0x2000
#define BUF_COUNT		64
#define STATUS_SIZE		0x100
/* buffer 0's status runs on into the decoder's and the cache's registers */
#define STATUS_POOL_SIZE	(BUF_COUNT * STATUS_SIZE + 0x1800)
#define STATUS_OF(block)	((block) / 2)

#define VDEC_ANY_BUF		0xffff
#define VDEC_STOP_US		100000
#define VDEC_CLOSE_MS		1000
#define VDEC_LOOK_TIME		msecs_to_jiffies(20)
#define VDEC_STUCK_TIME		HZ

/*
 * The user interface. The ioctl numbers carry the size of a pointer, not the
 * argument's, and VeriSilicon's releases differ in struct vdec_exchange: this
 * is the one of the A1's libimp.
 */
struct vdec_regsize {
	__u32 slice;
	__u32 id;
	__u32 type;
	__u32 size;
};

struct vdec_core_param {
	__u32 slice;
	__u32 id;
	__u32 type;
	__u32 size;
	__u32 asic_id;
};

struct vdec_subsys {
	__u32 count;
	__u32 vcmd_count;
};

struct vdec_pools {
	__u32 virt;
	__u32 phys;
	__u32 mmu_phys;
	__u32 total_size;
	__u16 unit_size;
	__u32 status_virt;
	__u32 status_phys;
	__u32 status_mmu_phys;
	__u32 status_total_size;
	__u16 status_unit_size;
	__u32 base_ddr;
};

struct vdec_config {
	__u16 module_type;
	__u16 core_num;
	__u16 main_addr;
	__u16 dec400_addr;
	__u16 cache_addr;
	__u16 mmu_addr;
	__u16 mmu_write_addr;
	__u16 axife_addr;
	__u16 status_buf_id;
	__u32 hw_id;
};

struct vdec_exchange {
	__u64 executing_time;
	__u16 module_type;
	__u16 size;
	__u16 priority;
	__u16 buf_id;
	__u16 core_id;
};

static_assert(sizeof(struct vdec_pools) == 44);
static_assert(sizeof(struct vdec_config) == 24);
static_assert(sizeof(struct vdec_exchange) == 24);

#define VDEC_IOC_BASE		_IOR('k', 3, __u32)
#define VDEC_IOC_BLOCK_SIZE	_IOR('k', 4, __u32)
#define VDEC_IOC_BASES		_IOR('k', 7, __u32)
#define VDEC_IOC_CORES		_IOR('k', 8, __u32)
#define VDEC_IOC_BLOCK_ID	_IOWR('k', 20, __u32)
#define VDEC_IOC_FORMAT_CORE	_IOR('k', 21, __u32)
#define VDEC_IOC_BUILD_ID	_IOWR('k', 24, __u32)
#define VDEC_IOC_SUBSYS		_IOWR('k', 25, __u32)
#define VDEC_IOC_POOLS		_IOWR('v', 20, __u32)
#define VDEC_IOC_CONFIG		_IOWR('v', 24, __u32)
#define VDEC_IOC_RESERVE	_IOWR('v', 25, __u32)
#define VDEC_IOC_RUN		_IOR('v', 26, __u32)
#define VDEC_IOC_WAIT		_IOR('v', 27, __u32)
#define VDEC_IOC_RELEASE	_IOR('v', 28, __u32)

#define VDEC_MAX_CORES		4	/* of the interface; the A1 has one */
#define VDEC_MODULE_DECODER	2
#define VDEC_NO_BLOCK		0xffff

enum vdec_block {
	VDEC_BLOCK_DECODER = 0,
	VDEC_BLOCK_VCMD = 3,
	VDEC_BLOCK_CACHE = 7,
	VDEC_BLOCK_SHAPER = 8,		/* part of the cache's block */
};

/* what libimp reads of a buffer's end */
enum vdec_status {
	VDEC_STATUS_OK,
	VDEC_STATUS_CMDERR,
	VDEC_STATUS_BUSERR,
};

enum vdec_buf_state {
	BUF_FREE,
	BUF_RESERVED,
	BUF_QUEUED,			/* the sequencer has it */
	BUF_DONE,
};

static bool sync_output = true;
module_param(sync_output, bool, 0644);
MODULE_PARM_DESC(sync_output, "drop a picture's old lines from the CPU's cache before decoding it (default); 0 for a display-only system");

struct vdec_file;

struct vdec_buf {
	enum vdec_buf_state state;
	struct vdec_file *owner;
	struct list_head entry;		/* vdec->queue, then owner->done */
	struct vdec_buf *prev;		/* the buffer that jumps to this one */
	u32 size;
	enum vdec_status status;
	bool released;			/* free it as soon as it can be */
	bool passed;			/* the sequencer has left its last jump */
};

struct vdec {
	struct device *dev;
	void __iomem *regs;
	resource_size_t phys;
	int irq;
	struct clk *clk;
	phys_addr_t rmem, rmem_size;	/* 0: no cached mapping to look after */
	u32 core_id, build_id, cache_id;
	u32 hw_id;
	struct miscdevice misc;
	struct vdec_rec *rec;

	u32 *pool;
	dma_addr_t pool_dma;
	void *status;
	dma_addr_t status_dma;
	u32 *vcmd_mem;			/* the registers the buffers copy out */
	dma_addr_t vcmd_mem_dma;

	struct mutex run_mutex;		/* starts, stops, and vpu_work_lock() */
	struct work_struct recover_work;
	struct timer_list look;
	wait_queue_head_t done_wait;
	wait_queue_head_t free_wait;

	spinlock_t lock;		/* all below, and struct vdec_file */
	struct vdec_buf bufs[BUF_COUNT];
	unsigned int last_id;		/* reserved last */
	struct list_head queue;		/* in the order they run */
	struct vdec_buf *tail;		/* the last one linked */
	u32 ready_count;
	bool running;
	bool has_vpu;			/* vpu_work_lock() is held */
	u32 error;			/* interrupt status for recover_work */
	u32 done_count;
	u32 head_count;			/* done_count when the head of the queue started */
	unsigned long head_start;
};

struct vdec_file {
	struct vdec *vdec;
	struct list_head done;		/* not yet reported */
	unsigned int queued;
};

static unsigned int vdec_buf_id(struct vdec *vdec, struct vdec_buf *buf)
{
	return buf - vdec->bufs;
}

static u32 *vdec_buf_words(struct vdec *vdec, struct vdec_buf *buf)
{
	return vdec->pool + vdec_buf_id(vdec, buf) * (BUF_SIZE / 4);
}

static dma_addr_t vdec_buf_dma(struct vdec *vdec, struct vdec_buf *buf)
{
	return vdec->pool_dma + vdec_buf_id(vdec, buf) * BUF_SIZE;
}

static u32 vdec_vcmd_read(struct vdec *vdec, unsigned int reg)
{
	return readl(vdec->regs + VDEC_VCMD + reg);
}

static void vdec_vcmd_write(struct vdec *vdec, unsigned int reg, u32 val)
{
	writel(val, vdec->regs + VDEC_VCMD + reg);
}

/* ---- buffers, all with vdec->lock held ------------------------------------------- */

static void vdec_buf_put(struct vdec *vdec, struct vdec_buf *buf)
{
	if (!buf->released || !buf->passed || buf->state == BUF_QUEUED)
		return;
	buf->state = BUF_FREE;
	wake_up_interruptible(&vdec->free_wait);
}

static void vdec_buf_release(struct vdec *vdec, struct vdec_buf *buf)
{
	if (buf->state == BUF_DONE)
		list_del_init(&buf->entry);
	if (buf->state != BUF_QUEUED)
		buf->owner = NULL;
	buf->released = true;
	vdec_buf_put(vdec, buf);
}

/* the sequencer is past the jump at the end of this buffer */
static void vdec_buf_passed(struct vdec *vdec, struct vdec_buf *buf)
{
	if (!buf)
		return;
	buf->passed = true;
	vdec_buf_put(vdec, buf);
}

static void vdec_buf_done(struct vdec *vdec, struct vdec_buf *buf, enum vdec_status status)
{
	struct vdec_file *file = buf->owner;

	list_del_init(&buf->entry);
	buf->state = BUF_DONE;
	buf->status = status;
	vdec->done_count++;
	vdec_rec_done(vdec->rec, vdec_buf_id(vdec, buf), status,
		      vdec->status + STATUS_OF(VDEC_CORE) + vdec_buf_id(vdec, buf) * STATUS_SIZE,
		      STATUS_SIZE);
	vdec_buf_passed(vdec, buf->prev);
	buf->prev = NULL;

	if (file) {
		file->queued--;
		if (buf->released)
			buf->owner = NULL;
		else
			list_add_tail(&buf->entry, &file->done);
	}
	vdec_buf_put(vdec, buf);
}

/*
 * The last thing a buffer does before its jump is to copy all sequencer
 * registers out, its id among them: it and those before it have run.
 */
static bool vdec_collect(struct vdec *vdec)
{
	unsigned int id = READ_ONCE(vdec->vcmd_mem[VCMD_BUF_ID / 4]);
	struct vdec_buf *buf, *tmp;

	if (id >= BUF_COUNT || vdec->bufs[id].state != BUF_QUEUED)
		return false;
	list_for_each_entry_safe(buf, tmp, &vdec->queue, entry) {
		vdec_buf_done(vdec, buf, VDEC_STATUS_OK);
		if (vdec_buf_id(vdec, buf) == id)
			break;
	}
	return true;
}

/*
 * The registers may be touched between these two only, with the clock on. A
 * JPEG job on HELIX leaves one read too many in the decoder's register port
 * if the decoder has its clock then: from there on every read of a register
 * returns the value of the read before, over module reloads, until a reset of
 * the SoC. soc-vpu gives up its own hold on the clock around a job.
 */
static void vdec_get_vpu(struct vdec *vdec)
{
	lockdep_assert_held(&vdec->run_mutex);
	spin_lock_irq(&vdec->lock);
	if (!vdec->has_vpu) {
		spin_unlock_irq(&vdec->lock);
		vpu_work_lock();
		spin_lock_irq(&vdec->lock);
		clk_enable(vdec->clk);
		vdec->has_vpu = true;
	}
	spin_unlock_irq(&vdec->lock);
}

/* with vdec->lock held, and the sequencer parked or stopped */
static void vdec_put_vpu(struct vdec *vdec)
{
	if (!vdec->has_vpu || !list_empty(&vdec->queue))
		return;
	vdec->has_vpu = false;
	clk_disable(vdec->clk);
	vpu_work_unlock();
}

/*
 * Give the VPU back when all is done. The last buffer is done a few commands
 * before the sequencer parks and interrupts, and nobody could answer that
 * interrupt without the clock: wait for it, and answer it.
 */
static void vdec_idle(struct vdec *vdec)
{
	if (!vdec->has_vpu || !list_empty(&vdec->queue) ||
	    (vdec_vcmd_read(vdec, VCMD_STATE) & VCMD_STATE_MASK) != VCMD_STATE_PARKED)
		return;
	vdec_vcmd_write(vdec, VCMD_INT, vdec_vcmd_read(vdec, VCMD_INT));
	vdec_vcmd_read(vdec, VCMD_INT);
	vdec_put_vpu(vdec);
}

/* ---- the sequencer ---------------------------------------------------------------- */

/*
 * Let the jump at the end of prev, where the sequencer may be parked, go to buf.
 * It goes only once the ready count is above the number of buffers that have run.
 */
static void vdec_link(struct vdec *vdec, struct vdec_buf *prev, struct vdec_buf *buf)
{
	u32 *end = vdec_buf_words(vdec, prev) + prev->size / 4;

	end[-1] = vdec_buf_id(vdec, buf);
	end[-2] = 0;
	end[-3] = vdec_buf_dma(vdec, buf);
	dma_wmb();
	end[-4] = CMD_JMP | CMD_JMP_READY | DIV_ROUND_UP(buf->size, 8);
	buf->prev = prev;
}

/* the head of the queue starts now */
static void vdec_watch(struct vdec *vdec)
{
	vdec->head_count = vdec->done_count;
	vdec->head_start = jiffies;
	mod_timer(&vdec->look, jiffies + VDEC_LOOK_TIME);
}

/* start the idle sequencer at the head of the queue */
static void vdec_start(struct vdec *vdec)
{
	struct vdec_buf *first = list_first_entry(&vdec->queue, struct vdec_buf, entry);
	struct vdec_buf *buf, *prev = NULL;

	vdec->ready_count = 0;
	list_for_each_entry(buf, &vdec->queue, entry) {
		if (prev)
			vdec_link(vdec, prev, buf);
		prev = buf;
		vdec->ready_count++;
	}
	vdec->tail = prev;
	vdec->vcmd_mem[VCMD_BUF_ID / 4] = 0;	/* no buffer of this run is done */
	dma_wmb();

	vdec_vcmd_write(vdec, VCMD_BUF_ID, vdec_buf_id(vdec, first));
	vdec_vcmd_write(vdec, VCMD_CTRL, VCMD_CTRL_OUT_CLK_ON);
	vdec_vcmd_write(vdec, VCMD_INT, vdec_vcmd_read(vdec, VCMD_INT));
	vdec_vcmd_write(vdec, VCMD_INT_EN, VCMD_INT_ALL);
	vdec_vcmd_write(vdec, VCMD_TIMEOUT, VCMD_TIMEOUT_VALUE);
	vdec_vcmd_write(vdec, VCMD_ADDR, vdec_buf_dma(vdec, first));
	vdec_vcmd_write(vdec, VCMD_ADDR_MSB, 0);
	vdec_vcmd_write(vdec, VCMD_LEN, DIV_ROUND_UP(first->size, 8));
	vdec_vcmd_write(vdec, VCMD_AXI, VCMD_AXI_BURST_16);
	vdec_vcmd_write(vdec, VCMD_READY_COUNT, vdec->ready_count);
	vdec_vcmd_write(vdec, VCMD_EXT_INT_GATE, ~0);
	vdec->running = true;
	vdec_vcmd_write(vdec, VCMD_CTRL, VCMD_CTRL_START);
	vdec_watch(vdec);
}

static void vdec_reset(struct vdec *vdec)
{
	vdec_vcmd_write(vdec, VCMD_INT_EN, 0);
	vdec_vcmd_write(vdec, VCMD_CTRL, VCMD_CTRL_RESET_ALL);
	vdec_vcmd_write(vdec, VCMD_INT, vdec_vcmd_read(vdec, VCMD_INT));
	vdec_vcmd_write(vdec, VCMD_CTRL, 0);
	/* open after a reset: the decoder's own interrupt would get through */
	vdec_vcmd_write(vdec, VCMD_EXT_INT_GATE, ~0);
}

/*
 * Stop the sequencer, whatever it does; returns the id of the buffer it was
 * at. With run_mutex held and the interrupt disabled.
 */
static unsigned int vdec_stop(struct vdec *vdec)
{
	void __iomem *core = vdec->regs + VDEC_CORE;
	void __iomem *cache = vdec->regs + VDEC_CACHE;
	unsigned int id;
	u32 val;

	vdec_vcmd_write(vdec, VCMD_CTRL, 0);
	if (readl_poll_timeout(vdec->regs + VDEC_VCMD + VCMD_STATE, val,
			       !(val & VCMD_STATE_MASK), 100, VDEC_STOP_US)) {
		/* it waits for a picture that does not end */
		dev_warn(vdec->dev, "reset at buffer %u, state %u, command 0x%x, decoder 0x%x\n",
			 vdec_vcmd_read(vdec, VCMD_BUF_ID), val & VCMD_STATE_MASK,
			 vdec_vcmd_read(vdec, VCMD_CMD), readl(core + CORE_CTRL));
	}
	id = vdec_vcmd_read(vdec, VCMD_BUF_ID);
	if (readl(core + CORE_CTRL) & CORE_CTRL_E) {
		writel(CORE_CTRL_ABORT | CORE_CTRL_IRQ_DIS, core + CORE_CTRL);
		if (readl_poll_timeout(core + CORE_CTRL, val, !(val & CORE_CTRL_E),
				       100, VDEC_STOP_US))
			dev_err(vdec->dev, "the decoder does not stop, 0x%x\n", val);
		writel(0, cache + CACHE_E);
		writel(0, cache + CACHE_SHAPER_E);
		writel(0, core + CORE_CTRL);
	}
	vdec_reset(vdec);
	return id;
}

/*
 * Get going again after an error, or without the buffers of a file that is
 * closed. The buffer the sequencer was at does not run a second time.
 */
static void vdec_recover(struct vdec *vdec, struct vdec_file *cancel)
{
	struct vdec_buf *buf, *tmp;
	enum vdec_status status;
	unsigned int i, id;
	u32 error;

	disable_irq(vdec->irq);
	vdec_get_vpu(vdec);
	id = vdec_stop(vdec);

	spin_lock_irq(&vdec->lock);
	vdec_collect(vdec);
	error = vdec->error;
	vdec->error = 0;
	vdec->running = false;
	status = error & VCMD_INT_BUSERR ? VDEC_STATUS_BUSERR : VDEC_STATUS_CMDERR;
	if (id < BUF_COUNT && vdec->bufs[id].state == BUF_QUEUED) {
		list_for_each_entry_safe(buf, tmp, &vdec->queue, entry) {
			if (vdec_buf_id(vdec, buf) == id) {
				vdec_buf_done(vdec, buf, status);
				break;
			}
			vdec_buf_done(vdec, buf, VDEC_STATUS_OK);
		}
	}
	list_for_each_entry_safe(buf, tmp, &vdec->queue, entry)
		if (cancel && buf->owner == cancel)
			vdec_buf_done(vdec, buf, VDEC_STATUS_CMDERR);
	/* the sequencer is at no jump any more, and vdec_start() links anew */
	for (i = 0; i < BUF_COUNT; i++) {
		vdec->bufs[i].prev = NULL;
		if (vdec->bufs[i].state != BUF_QUEUED)
			vdec_buf_passed(vdec, &vdec->bufs[i]);
	}
	vdec->tail = NULL;
	if (!list_empty(&vdec->queue))
		vdec_start(vdec);
	vdec_put_vpu(vdec);
	spin_unlock_irq(&vdec->lock);
	enable_irq(vdec->irq);

	if (error)
		dev_err(vdec->dev, "buffer %u failed, status 0x%x\n", id, error);
	wake_up_all(&vdec->done_wait);
}

static void vdec_recover_work(struct work_struct *work)
{
	struct vdec *vdec = container_of(work, struct vdec, recover_work);

	mutex_lock(&vdec->run_mutex);
	/* a close may have been faster */
	if (READ_ONCE(vdec->error))
		vdec_recover(vdec, NULL);
	mutex_unlock(&vdec->run_mutex);
}

static irqreturn_t vdec_irq(int irq, void *data)
{
	struct vdec *vdec = data;
	u32 status;

	spin_lock(&vdec->lock);
	status = vdec->has_vpu ? vdec_vcmd_read(vdec, VCMD_INT) : 0;
	if (!status) {
		spin_unlock(&vdec->lock);
		return IRQ_NONE;
	}
	vdec_vcmd_write(vdec, VCMD_INT, status);
	if (status & VCMD_INT_ERRORS) {
		vdec_vcmd_write(vdec, VCMD_INT_EN, 0);
		vdec->error = status;
		schedule_work(&vdec->recover_work);
	} else {
		/* acknowledged first, or the end of the next buffer is lost */
		vdec_vcmd_read(vdec, VCMD_INT);
		vdec_collect(vdec);
		vdec_idle(vdec);
	}
	spin_unlock(&vdec->lock);
	wake_up_all(&vdec->done_wait);
	return IRQ_HANDLED;
}

/*
 * The sequencer interrupts when the queue runs dry, which with many streams
 * may take its time: look for finished pictures meanwhile. More often costs
 * CPU time, 4 ms a fifth with 16 streams. A buffer that libimp has got wrong
 * can also leave the sequencer waiting for a picture that nobody decodes, and
 * its own timeout does not see that.
 */
static void vdec_look(struct timer_list *t)
{
	struct vdec *vdec = timer_container_of(vdec, t, look);
	unsigned long flags;
	bool done;

	spin_lock_irqsave(&vdec->lock, flags);
	done = vdec_collect(vdec);
	if (vdec->done_count != vdec->head_count) {
		vdec->head_count = vdec->done_count;
		vdec->head_start = jiffies;
	}
	vdec_idle(vdec);
	if (vdec->has_vpu && !vdec->error) {
		if (time_after(jiffies, vdec->head_start + VDEC_STUCK_TIME)) {
			vdec->error = VCMD_INT_TIMEOUT;
			schedule_work(&vdec->recover_work);
		} else {
			mod_timer(&vdec->look, jiffies + VDEC_LOOK_TIME);
		}
	}
	spin_unlock_irqrestore(&vdec->lock, flags);
	if (done)
		wake_up_all(&vdec->done_wait);
}

/* the raster output of the decoder's two post-processors, core registers */
static const unsigned int vdec_outputs[] = { 320, 342 };

#define OUT_E			0		/* bit 0 */
#define OUT_LUMA		6
#define OUT_CHROMA		8
#define OUT_STRIDES		9		/* luma << 16 | chroma, bytes */
#define OUT_SIZE		12		/* width << 16 | height */
#define OUT_REGS		13

static bool vdec_in_rmem(struct vdec *vdec, u32 phys, u32 len)
{
	return len && phys >= vdec->rmem && len <= vdec->rmem_size &&
	       phys - vdec->rmem <= vdec->rmem_size - len;
}

/*
 * rmem.ko maps the pictures cacheable for libimp, as the vendor kernels do, and
 * libimp's IMP_VDEC_GetFrame() leaves the cache alone: without this a CPU
 * reader gets lines of the picture that was in the buffer before.
 *
 * The buffer is clean, only the CPU's reads brought it in. The L1 caches go as
 * a whole, a line at a time through the picture takes ten times as long. The
 * L2 does not: filling it again costs more than the walk.
 */
static void vdec_sync_output(struct vdec *vdec, unsigned int id, u32 size)
{
	const u32 *words = vdec_buf_words(vdec, &vdec->bufs[id]);
	u32 count = size / 4;
	u32 i, n, k, regs, first, height, luma, chroma;
	unsigned long start;

	for (i = 0; i < count; i += n) {
		u32 w = words[i];

		switch (w & CMD_OP_MASK) {
		case CMD_WREG:
			regs = (w >> 16) & 0x7ff;
			n = round_up(1 + regs, 2);
			if ((w & 0xffff) < VDEC_CORE || i + 1 + regs > count)
				break;
			first = ((w & 0xffff) - VDEC_CORE) / 4;
			for (k = 0; k < ARRAY_SIZE(vdec_outputs); k++) {
				const u32 *out = &words[i + 1] + vdec_outputs[k] - first;

				if (first > vdec_outputs[k] ||
				    vdec_outputs[k] + OUT_REGS > first + regs || !(out[OUT_E] & 1))
					continue;
				height = out[OUT_SIZE] & 0xffff;
				luma = (out[OUT_STRIDES] >> 16) * height;
				chroma = (out[OUT_STRIDES] & 0xffff) * DIV_ROUND_UP(height, 2);
				if (!vdec_in_rmem(vdec, out[OUT_LUMA], luma) ||
				    !vdec_in_rmem(vdec, out[OUT_CHROMA], chroma))
					continue;
				preempt_disable();
				r4k_blast_dcache();	/* both cores, see rmem_cache.h */
				preempt_enable();
				start = CKSEG0ADDR(out[OUT_LUMA]);
				blast_scache_range(start, start + luma);
				start = CKSEG0ADDR(out[OUT_CHROMA]);
				blast_scache_range(start, start + chroma);
				__sync();
			}
			break;
		case CMD_RREG(0, 0):
		case CMD_JMP:
			n = 4;
			break;
		default:
			n = 2;
		}
	}
}

static bool vdec_is_reserved(struct vdec *vdec, struct vdec_file *file, unsigned int id)
{
	bool ret;

	spin_lock_irq(&vdec->lock);
	ret = vdec->bufs[id].state == BUF_RESERVED && vdec->bufs[id].owner == file;
	spin_unlock_irq(&vdec->lock);
	return ret;
}

/* hand a buffer with its commands in place to the sequencer */
static int vdec_run(struct vdec *vdec, struct vdec_file *file, unsigned int id, u32 size)
{
	struct vdec_buf *buf = &vdec->bufs[id];
	u32 *words = vdec_buf_words(vdec, buf);
	u32 *end = words + size / 4;
	bool was_empty;

	if (size % 8 || size < (HEAD_WORDS + TAIL_WORDS) * 4 || size > BUF_SIZE)
		return -EINVAL;

	mutex_lock(&vdec->run_mutex);
	spin_lock_irq(&vdec->lock);
	while (!vdec->has_vpu) {
		spin_unlock_irq(&vdec->lock);
		vdec_get_vpu(vdec);
		spin_lock_irq(&vdec->lock);
	}
	if (buf->state != BUF_RESERVED || buf->owner != file)
		goto refuse;
	/* these two copy to an address that only the driver knows */
	if (words[0] != CMD_RREG(1, VCMD_BUF_ID) || end[-8] != CMD_RREG(VCMD_REGS, 0) ||
	    (end[-4] & CMD_OP_MASK) != CMD_JMP) {
		dev_err_ratelimited(vdec->dev,
				    "buffer %u: 0x%08x .. 0x%08x .. 0x%08x is no command buffer\n",
				    id, words[0], end[-8], end[-4]);
		goto refuse;
	}

	words[1] = vdec->vcmd_mem_dma + VDEC_VCMD_SIZE;
	words[2] = 0;
	end[-7] = vdec->vcmd_mem_dma;
	end[-6] = 0;
	end[-4] = CMD_JMP;
	end[-3] = 0;
	end[-2] = 0;
	end[-1] = id;
	dma_wmb();

	buf->size = size;
	buf->state = BUF_QUEUED;
	buf->passed = false;
	buf->prev = NULL;
	was_empty = list_empty(&vdec->queue);
	list_add_tail(&buf->entry, &vdec->queue);
	if (file)
		file->queued++;
	if (!vdec->running) {
		vdec_start(vdec);
	} else {
		vdec_link(vdec, vdec->tail, buf);
		vdec->tail = buf;
		vdec_vcmd_write(vdec, VCMD_READY_COUNT, ++vdec->ready_count);
		if (was_empty)
			vdec_watch(vdec);
	}
	spin_unlock_irq(&vdec->lock);
	mutex_unlock(&vdec->run_mutex);
	return 0;

refuse:
	vdec_put_vpu(vdec);
	spin_unlock_irq(&vdec->lock);
	mutex_unlock(&vdec->run_mutex);
	return -EINVAL;
}

/* ---- the file ---------------------------------------------------------------------- */

/*
 * Buffer 0 is the driver's own, and 0 is "none" to libimp. The others go round,
 * as in VeriSilicon's driver: libimp's thread that releases a buffer still
 * clears the start bit in its note of it after the ioctl, and a picture that
 * has got the buffer by then goes without. The decoder hung in 15 of 30 runs
 * with 16 streams and the lowest free buffer, in none of 30 this way.
 */
static unsigned int vdec_get_free(struct vdec *vdec, struct vdec_file *file)
{
	unsigned int i, id = 0;

	spin_lock_irq(&vdec->lock);
	for (i = 1; i < BUF_COUNT; i++) {
		struct vdec_buf *buf;

		vdec->last_id = vdec->last_id % (BUF_COUNT - 1) + 1;
		buf = &vdec->bufs[vdec->last_id];
		if (buf->state != BUF_FREE)
			continue;
		buf->state = BUF_RESERVED;
		buf->owner = file;
		buf->released = false;
		buf->passed = true;
		id = vdec->last_id;
		break;
	}
	spin_unlock_irq(&vdec->lock);
	return id;
}

static unsigned int vdec_get_done(struct vdec *vdec, struct vdec_file *file)
{
	struct vdec_buf *buf;
	unsigned int id = 0;

	spin_lock_irq(&vdec->lock);
	buf = list_first_entry_or_null(&file->done, struct vdec_buf, entry);
	if (buf) {
		list_del_init(&buf->entry);
		id = vdec_buf_id(vdec, buf);
	}
	spin_unlock_irq(&vdec->lock);
	return id;
}

static bool vdec_is_done(struct vdec *vdec, struct vdec_file *file, unsigned int id, int *ret)
{
	struct vdec_buf *buf = &vdec->bufs[id];
	bool done = true;

	spin_lock_irq(&vdec->lock);
	if (buf->owner != file || buf->state == BUF_FREE || buf->state == BUF_RESERVED) {
		*ret = -EINVAL;
	} else if (buf->state == BUF_DONE) {
		list_del_init(&buf->entry);
		*ret = buf->status;
	} else {
		done = false;
	}
	spin_unlock_irq(&vdec->lock);
	return done;
}

/* wait for buffer id, or for any of the file's: the answer is in *res */
static int vdec_wait(struct vdec *vdec, struct vdec_file *file, unsigned int id, u16 *res)
{
	unsigned int got;
	int ret = 0;

	*res = 0;
	if (id == VDEC_ANY_BUF) {
		/* not restarted after a signal: libimp's thread looks at its flags then */
		ret = wait_event_interruptible(vdec->done_wait,
					       (got = vdec_get_done(vdec, file)));
		if (ret)
			return -EINTR;
		*res = got;
		return 0;
	}
	if (id >= BUF_COUNT)
		return -EINVAL;
	if (wait_event_interruptible(vdec->done_wait, vdec_is_done(vdec, file, id, &ret)))
		return -EINTR;
	if (ret < 0)
		return ret;
	*res = ret;
	return 0;
}

static int vdec_release_buf(struct vdec *vdec, struct vdec_file *file, unsigned int id)
{
	int ret = -EINVAL;

	if (!id || id >= BUF_COUNT)
		return ret;
	spin_lock_irq(&vdec->lock);
	if (vdec->bufs[id].state != BUF_FREE && vdec->bufs[id].owner == file) {
		vdec_buf_release(vdec, &vdec->bufs[id]);
		ret = 0;
	}
	spin_unlock_irq(&vdec->lock);
	return ret;
}

static u32 vdec_block_size(u32 id, u32 type)
{
	if (id)
		return 0;
	switch (type) {
	case VDEC_BLOCK_DECODER:
		return VDEC_CORE_SIZE;
	case VDEC_BLOCK_VCMD:
		return VDEC_VCMD_SIZE;
	case VDEC_BLOCK_CACHE:
	case VDEC_BLOCK_SHAPER:
		return VDEC_CACHE_SIZE;
	default:
		return 0;
	}
}

static u32 vdec_block_id(struct vdec *vdec, u32 type)
{
	switch (type) {
	case VDEC_BLOCK_DECODER:
		return vdec->core_id;
	case VDEC_BLOCK_VCMD:
		return vdec->hw_id;
	case VDEC_BLOCK_CACHE:
	case VDEC_BLOCK_SHAPER:
		return vdec->cache_id;
	default:
		return 0;
	}
}

/* the first half of the interface: what the decoder is */
static long vdec_ioctl_info(struct vdec *vdec, unsigned int cmd, void __user *arg)
{
	switch (cmd) {
	case VDEC_IOC_SUBSYS: {
		struct vdec_subsys p = { .count = 1, .vcmd_count = 1 };

		return copy_to_user(arg, &p, sizeof(p)) ? -EFAULT : 0;
	}
	case VDEC_IOC_CORES:
		return put_user(1, (u32 __user *)arg);
	case VDEC_IOC_BASE: {
		u32 core;

		if (get_user(core, (u32 __user *)arg) || core)
			return -EFAULT;
		return put_user((u32)vdec->phys + VDEC_CORE, (u32 __user *)arg);
	}
	case VDEC_IOC_BASES: {
		u32 p[VDEC_MAX_CORES] = { vdec->phys + VDEC_CORE };

		return copy_to_user(arg, p, sizeof(p)) ? -EFAULT : 0;
	}
	case VDEC_IOC_BLOCK_SIZE: {
		struct vdec_regsize p;

		if (copy_from_user(&p, arg, sizeof(p)) || p.id >= VDEC_MAX_CORES)
			return -EFAULT;
		p.size = vdec_block_size(p.id, p.type);
		return copy_to_user(arg, &p, sizeof(p)) ? -EFAULT : 0;
	}
	case VDEC_IOC_BLOCK_ID: {
		struct vdec_core_param p;

		if (copy_from_user(&p, arg, sizeof(p)))
			return -EFAULT;
		p.size = vdec_block_size(p.id, p.type);
		if (!p.size)
			return -EFAULT;
		p.asic_id = vdec_block_id(vdec, p.type);
		return copy_to_user(arg, &p, sizeof(p)) ? -EFAULT : 0;
	}
	case VDEC_IOC_BUILD_ID: {
		u32 core;

		if (get_user(core, (u32 __user *)arg) || core)
			return -EFAULT;
		return put_user(vdec->build_id, (u32 __user *)arg);
	}
	case VDEC_IOC_FORMAT_CORE:
		/* for decoders without a sequencer; the vendor's fails here, too */
		return -EPERM;
	default:
		return -ENOTTY;
	}
}

static long vdec_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct vdec_file *file = filp->private_data;
	struct vdec *vdec = file->vdec;
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case VDEC_IOC_POOLS: {
		struct vdec_pools p = {
			.phys = vdec->pool_dma,
			.total_size = BUF_COUNT * BUF_SIZE,
			.unit_size = BUF_SIZE,
			.status_phys = vdec->status_dma,
			.status_total_size = STATUS_POOL_SIZE,
			.status_unit_size = STATUS_SIZE,
		};

		return copy_to_user(uarg, &p, sizeof(p)) ? -EFAULT : 0;
	}
	case VDEC_IOC_CONFIG: {
		struct vdec_config p;
		u16 type;

		if (get_user(type, (u16 __user *)uarg))
			return -EFAULT;
		memset(&p, 0, sizeof(p));
		p.module_type = type;
		p.main_addr = VDEC_NO_BLOCK;
		p.dec400_addr = VDEC_NO_BLOCK;
		p.cache_addr = VDEC_NO_BLOCK;
		p.mmu_addr = VDEC_NO_BLOCK;
		p.mmu_write_addr = VDEC_NO_BLOCK;
		p.axife_addr = VDEC_NO_BLOCK;
		p.hw_id = VCMD_ID_1_0_C;
		if (type == VDEC_MODULE_DECODER) {
			p.core_num = 1;
			p.main_addr = VDEC_CORE;
			p.cache_addr = VDEC_CACHE;
			p.hw_id = vdec->hw_id;
		}
		return copy_to_user(uarg, &p, sizeof(p)) ? -EFAULT : 0;
	}
	case VDEC_IOC_RESERVE: {
		struct vdec_exchange p;
		unsigned int id;
		int ret;

		if (copy_from_user(&p, uarg, sizeof(p)))
			return -EFAULT;
		if (p.module_type != VDEC_MODULE_DECODER || p.size > BUF_SIZE)
			return -EINVAL;
		ret = wait_event_interruptible(vdec->free_wait, (id = vdec_get_free(vdec, file)));
		if (ret)
			return ret;
		p.buf_id = id;
		p.size = BUF_SIZE;
		if (copy_to_user(uarg, &p, sizeof(p))) {
			vdec_release_buf(vdec, file, id);
			return -EFAULT;
		}
		return 0;
	}
	case VDEC_IOC_RUN: {
		struct vdec_exchange p;

		if (copy_from_user(&p, uarg, sizeof(p)))
			return -EFAULT;
		if (!p.buf_id || p.buf_id >= BUF_COUNT)
			return -EINVAL;
		p.core_id = 0;
		if (copy_to_user(uarg, &p, sizeof(p)))
			return -EFAULT;
		if (p.size > BUF_SIZE || !vdec_is_reserved(vdec, file, p.buf_id))
			return -EINVAL;
		vdec_rec_commands(vdec->rec, p.buf_id,
				  vdec_buf_words(vdec, &vdec->bufs[p.buf_id]), p.size);
		if (sync_output)
			vdec_sync_output(vdec, p.buf_id, p.size);
		return vdec_run(vdec, file, p.buf_id, p.size);
	}
	case VDEC_IOC_WAIT: {
		int ret;
		u16 id;

		if (get_user(id, (u16 __user *)uarg))
			return -EFAULT;
		ret = vdec_wait(vdec, file, id, &id);
		return put_user(id, (u16 __user *)uarg) ? -EFAULT : ret;
	}
	case VDEC_IOC_RELEASE: {
		u16 id;

		if (get_user(id, (u16 __user *)uarg))
			return -EFAULT;
		return vdec_release_buf(vdec, file, id);
	}
	default:
		return vdec_ioctl_info(vdec, cmd, uarg);
	}
}

static int vdec_open(struct inode *inode, struct file *filp)
{
	struct vdec *vdec = container_of(filp->private_data, struct vdec, misc);
	struct vdec_file *file;

	file = kzalloc_obj(*file);
	if (!file)
		return -ENOMEM;
	file->vdec = vdec;
	INIT_LIST_HEAD(&file->done);
	filp->private_data = file;
	return 0;
}

static bool vdec_file_idle(struct vdec *vdec, struct vdec_file *file)
{
	bool idle;

	spin_lock_irq(&vdec->lock);
	idle = !file->queued;
	spin_unlock_irq(&vdec->lock);
	return idle;
}

/* a killed process leaves pictures at work and buffers it never asked for */
static int vdec_release(struct inode *inode, struct file *filp)
{
	struct vdec_file *file = filp->private_data;
	struct vdec *vdec = file->vdec;
	unsigned int i;

	if (!wait_event_timeout(vdec->done_wait, vdec_file_idle(vdec, file),
				msecs_to_jiffies(VDEC_CLOSE_MS))) {
		mutex_lock(&vdec->run_mutex);
		vdec_recover(vdec, file);
		mutex_unlock(&vdec->run_mutex);
	}

	spin_lock_irq(&vdec->lock);
	for (i = 1; i < BUF_COUNT; i++)
		if (vdec->bufs[i].state != BUF_FREE && vdec->bufs[i].owner == file)
			vdec_buf_release(vdec, &vdec->bufs[i]);
	spin_unlock_irq(&vdec->lock);
	kfree(file);
	return 0;
}

static const struct file_operations vdec_fops = {
	.owner = THIS_MODULE,
	.open = vdec_open,
	.release = vdec_release,
	.unlocked_ioctl = vdec_ioctl,
};

/* ---- the device --------------------------------------------------------------------- */

/*
 * Copy all registers of the decoder and the cache's id into buffer 0's
 * status, where libimp looks for what the decoder can do, with the sequencer:
 * the first proof that it runs.
 */
static int vdec_read_config(struct vdec *vdec)
{
	struct vdec_buf *buf = &vdec->bufs[0];
	const u32 words[] = {
		CMD_RREG(1, VCMD_BUF_ID), 0, 0, 0,
		CMD_RREG(VDEC_CORE_SIZE / 4, VDEC_CORE),
		vdec->status_dma + STATUS_OF(VDEC_CORE), 0, 0,
		CMD_RREG(1, VDEC_CACHE), vdec->status_dma + STATUS_OF(VDEC_CACHE), 0, 0,
		CMD_RREG(VCMD_REGS, 0), 0, 0, 0,
		CMD_JMP, 0, 0, 0,
	};
	int ret, status;

	memcpy(vdec->pool, words, sizeof(words));
	buf->state = BUF_RESERVED;
	ret = vdec_run(vdec, NULL, 0, sizeof(words));
	if (ret)
		return ret;
	if (!wait_event_timeout(vdec->done_wait, vdec_is_done(vdec, NULL, 0, &status),
				msecs_to_jiffies(VDEC_CLOSE_MS)))
		return -ETIMEDOUT;
	return status ? -EIO : 0;
}

static void vdec_shutdown(void *data)
{
	struct vdec *vdec = data;

	disable_irq(vdec->irq);
	timer_shutdown_sync(&vdec->look);
	cancel_work_sync(&vdec->recover_work);
	mutex_lock(&vdec->run_mutex);
	vdec_get_vpu(vdec);
	vdec_stop(vdec);
	spin_lock_irq(&vdec->lock);
	vdec->running = false;
	INIT_LIST_HEAD(&vdec->queue);
	vdec_put_vpu(vdec);
	spin_unlock_irq(&vdec->lock);
	enable_irq(vdec->irq);
	mutex_unlock(&vdec->run_mutex);
}

static int vdec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct vdec *vdec;
	unsigned int i;
	bool known;
	int ret;

	vdec = devm_kzalloc(dev, sizeof(*vdec), GFP_KERNEL);
	if (!vdec)
		return -ENOMEM;
	vdec->dev = dev;
	mutex_init(&vdec->run_mutex);
	spin_lock_init(&vdec->lock);
	INIT_WORK(&vdec->recover_work, vdec_recover_work);
	timer_setup(&vdec->look, vdec_look, 0);
	INIT_LIST_HEAD(&vdec->queue);
	init_waitqueue_head(&vdec->done_wait);
	init_waitqueue_head(&vdec->free_wait);
	for (i = 0; i < BUF_COUNT; i++)
		INIT_LIST_HEAD(&vdec->bufs[i].entry);

	vdec->regs = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(vdec->regs))
		return PTR_ERR(vdec->regs);
	vdec->phys = res->start;
	vdec->irq = platform_get_irq(pdev, 0);
	if (vdec->irq < 0)
		return vdec->irq;
	vdec->clk = devm_clk_get_prepared(dev, "gate_vc8000d");
	if (IS_ERR(vdec->clk))
		return dev_err_probe(dev, PTR_ERR(vdec->clk), "no clock\n");
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	mutex_lock(&vdec->run_mutex);
	vdec_get_vpu(vdec);
	vdec->core_id = readl(vdec->regs + VDEC_CORE);
	vdec->build_id = readl(vdec->regs + VDEC_CORE + CORE_BUILD_ID);
	vdec->cache_id = readl(vdec->regs + VDEC_CACHE);
	vdec->hw_id = vdec_vcmd_read(vdec, VCMD_ID);
	known = vdec->core_id >> 16 == 0x8001 && vdec->hw_id > VCMD_ID_1_0_C &&
		(vdec->hw_id & VCMD_ID_MASK) == VCMD_ID_VALUE;
	if (known)
		vdec_reset(vdec);
	spin_lock_irq(&vdec->lock);
	vdec_put_vpu(vdec);
	spin_unlock_irq(&vdec->lock);
	mutex_unlock(&vdec->run_mutex);
	if (!known)
		return dev_err_probe(dev, -ENODEV, "unknown decoder 0x%x, sequencer 0x%x\n",
				     vdec->core_id, vdec->hw_id);

	/* libimp maps these through /dev/mem, by the addresses it is told */
	vdec->pool = dmam_alloc_coherent(dev, BUF_COUNT * BUF_SIZE, &vdec->pool_dma, GFP_KERNEL);
	vdec->status = dmam_alloc_coherent(dev, STATUS_POOL_SIZE, &vdec->status_dma, GFP_KERNEL);
	vdec->vcmd_mem = dmam_alloc_coherent(dev, STATUS_SIZE, &vdec->vcmd_mem_dma, GFP_KERNEL);
	if (!vdec->pool || !vdec->status || !vdec->vcmd_mem)
		return -ENOMEM;

	if (!rmem_cache_supported() || ingenic_rmem_region(&vdec->rmem, &vdec->rmem_size) ||
	    vdec->rmem + vdec->rmem_size > SZ_512M)
		vdec->rmem_size = 0;
	vdec->rec = vdec_rec_init(dev);
	ret = devm_request_irq(dev, vdec->irq, vdec_irq, 0, dev_name(dev), vdec);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, vdec_shutdown, vdec);
	if (ret)
		return ret;
	ret = vdec_read_config(vdec);
	if (ret)
		return dev_err_probe(dev, ret, "the sequencer does not run\n");

	vdec->misc.minor = MISC_DYNAMIC_MINOR;
	vdec->misc.name = "vdec";
	vdec->misc.fops = &vdec_fops;
	vdec->misc.parent = dev;
	platform_set_drvdata(pdev, vdec);
	ret = misc_register(&vdec->misc);
	if (ret)
		return ret;
	dev_info(dev, "decoder 0x%x build 0x%x, sequencer 0x%x\n", vdec->core_id,
		 vdec->build_id, vdec->hw_id);
	return 0;
}

static void vdec_remove(struct platform_device *pdev)
{
	struct vdec *vdec = platform_get_drvdata(pdev);

	misc_deregister(&vdec->misc);
}

static const struct of_device_id vdec_of_match[] = {
	{ .compatible = "ingenic,a1-vc8000d" },
	{ }
};
MODULE_DEVICE_TABLE(of, vdec_of_match);

static struct platform_driver vdec_driver = {
	.probe = vdec_probe,
	.remove = vdec_remove,
	.driver = {
		.name = "a1-vdec",
		.of_match_table = vdec_of_match,
		/* the open files keep the module, but not the device */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(vdec_driver);

MODULE_DESCRIPTION("Ingenic A1 video decoder (VC8000D) for libimp");
MODULE_LICENSE("GPL");
