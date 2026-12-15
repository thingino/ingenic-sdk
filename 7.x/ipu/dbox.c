// SPDX-License-Identifier: GPL-2.0
/*
 * Ingenic draw-box block for mainline 7.x: T40 and T41.
 *
 * libimp draws the rectangles, corner marks and lines of its OSD into a
 * frame in rmem with this block, one synchronous job per ioctl on /dev/dbox.
 * Ported from the vendor 4.4.94 driver; the ioctl ABI (dbox_ioctl.h) is
 * unchanged. The block does not clip: a box that leaves the picture, or a
 * corner mark of length 0, writes through memory (T41NQ, kernel corrupted),
 * so every job is checked against the picture before the hardware sees it.
 *
 * The T40 and T41 vendor drivers differ only in the clock gates, which the
 * mainline CGU chains, so one source and one set of limits serve both.
 */
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/soc/ingenic/rmem.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#include "dbox.h"
#include "dbox_ioctl.h"
#include "rmem_cache.h"

#define DBOX_CTRL		0x00
#define DBOX_YB			0x04
#define DBOX_CB			0x08
#define DBOX_STRIDE		0x0c
#define DBOX_IMG_WH		0x10
#define DBOX_COLOR_Y		0x14
#define DBOX_COLOR_U		0x18
#define DBOX_COLOR_V		0x1c
#define DBOX_RAM		0x20

#define DBOX_START		BIT(0)
#define DBOX_RESET		BIT(1)		/* clears itself */
#define DBOX_IRQ_MASK		BIT(3)
#define DBOX_DONE		BIT(4)		/* job finished: the interrupt, unless masked */
#define DBOX_BGRA		BIT(6)

/* fixed palette of the vendor driver: red, black, green, yellow (Y, U, V per byte) */
#define DBOX_PALETTE_Y		0xe195004c
#define DBOX_PALETTE_U		0x002b8054
#define DBOX_PALETTE_V		0x941580ff

#define DBOX_BUF_SIZE		(2 * 1024 * 1024)
#define DBOX_JOB_TIMEOUT_MS	2000
#define DBOX_RESET_TIMEOUT_US	10000

/* widths of the box RAM fields */
#define DBOX_MAX_COORD		0xfff
#define DBOX_MAX_LINE_W		7
#define DBOX_MAX_LINE_L		0x1ff

enum { DBOX_RECT, DBOX_HRECT, DBOX_HLINE, DBOX_VLINE };

struct jz_dbox {
	struct device *dev;
	void __iomem *base;
	int irq;
	struct clk *clk;
	struct miscdevice misc;

	struct mutex lock;		/* one job at a time, pbuf */
	spinlock_t reg_lock;		/* CTRL read-modify-write against the interrupt */
	struct completion done;
	struct completion done_buf;

	phys_addr_t rmem_base;
	phys_addr_t rmem_size;
	bool have_rmem;

	void *pbuf;
	dma_addr_t pbuf_dma;
};

/* a box as the block takes it: the vendor driver rounds these down to 4 */
struct dbox_box {
	u32 x, y, w, h, line_w, line_l, mode, color;
};

static bool check_addr = true;
module_param_named(dbox_check_addr, check_addr, bool, 0444);
MODULE_PARM_DESC(dbox_check_addr, "reject draw-box jobs whose picture lies outside rmem (default Y)");

static const struct of_device_id dbox_of_match[] = {
	{ .compatible = "ingenic,t40-drawbox" },
	{ .compatible = "ingenic,t41-drawbox" },
	{ }
};
MODULE_DEVICE_TABLE(of, dbox_of_match);

static struct platform_device *dbox_twin;

static inline u32 dbox_rd(struct jz_dbox *dbox, unsigned int off)
{
	return readl(dbox->base + off);
}

static inline void dbox_wr(struct jz_dbox *dbox, unsigned int off, u32 val)
{
	writel(val, dbox->base + off);
}

/* the START, RESET and DONE bits must not ride along on a read-modify-write */
static void dbox_ctrl_update(struct jz_dbox *dbox, u32 clear, u32 set)
{
	unsigned long flags;
	u32 ctrl;

	spin_lock_irqsave(&dbox->reg_lock, flags);
	ctrl = dbox_rd(dbox, DBOX_CTRL) & ~(DBOX_START | DBOX_RESET);
	dbox_wr(dbox, DBOX_CTRL, (ctrl & ~clear) | set);
	spin_unlock_irqrestore(&dbox->reg_lock, flags);
}

static int dbox_reset(struct jz_dbox *dbox)
{
	u32 ctrl;

	dbox_ctrl_update(dbox, 0, DBOX_RESET);
	return readl_poll_timeout(dbox->base + DBOX_CTRL, ctrl, !(ctrl & DBOX_RESET),
				  10, DBOX_RESET_TIMEOUT_US);
}

static bool dbox_range_ok(struct jz_dbox *dbox, u32 addr, u64 len)
{
	if (dbox->pbuf && addr >= dbox->pbuf_dma &&
	    addr - dbox->pbuf_dma <= DBOX_BUF_SIZE &&
	    len <= DBOX_BUF_SIZE - (addr - dbox->pbuf_dma))
		return true;
	if (!dbox->have_rmem)
		return true;
	return addr >= dbox->rmem_base && len <= dbox->rmem_size &&
	       addr - dbox->rmem_base <= dbox->rmem_size - len;
}

static void dbox_box_get(const struct dbox_ram *r, struct dbox_box *b)
{
	b->x = ALIGN_DOWN(r->box_x, 4);
	b->y = ALIGN_DOWN(r->box_y, 4);
	b->w = ALIGN_DOWN(r->box_w, 4);
	b->h = ALIGN_DOWN(r->box_h, 4);
	b->line_w = r->line_w;
	b->line_l = ALIGN_DOWN(r->line_l, 4);
	b->mode = r->box_mode;
	b->color = r->color_mode;
}

/*
 * What the block does for each mode (measured on a T41NQ and a T40XP): a
 * box covers x..x+w-1, y..y+h-1 and its lines are 2 * (line_w + 1) pixels
 * thick, inward; mode 2 ignores h, mode 3 ignores w.
 */
static bool dbox_box_ok(const struct dbox_box *b, u32 iw, u32 ih)
{
	u32 thick = 2 * (b->line_w + 1);

	if (b->x > DBOX_MAX_COORD || b->y > DBOX_MAX_COORD ||
	    b->w > DBOX_MAX_COORD || b->h > DBOX_MAX_COORD ||
	    b->line_w > DBOX_MAX_LINE_W || b->line_l > DBOX_MAX_LINE_L ||
	    b->mode > DBOX_VLINE || b->color > 3)
		return false;

	switch (b->mode) {
	case DBOX_HRECT:
		if (!b->line_l)
			return false;
		fallthrough;
	case DBOX_RECT:
		return b->w && b->h && b->x + b->w <= iw && b->y + b->h <= ih;
	case DBOX_HLINE:
		return b->w && b->x + b->w <= iw && b->y + thick <= ih;
	default:
		return b->h && b->y + b->h <= ih && b->x + thick <= iw;
	}
}

static int dbox_check_param(struct jz_dbox *dbox, const struct dbox_param *p)
{
	u64 len;
	u32 i;

	if (!p->img_w || !p->img_h || p->img_w > 0xffff || p->img_h > 0xffff ||
	    p->boxs_num > DBOX_MAX_BOXES || p->is_rgba > 1)
		return -EINVAL;

	len = (u64)p->img_w * p->img_h;
	len = p->is_rgba ? len * 4 : len + len / 2;
	if (check_addr && !dbox_range_ok(dbox, p->box_pbuf, len))
		return -EINVAL;

	for (i = 0; i < p->boxs_num; i++) {
		struct dbox_box b;

		dbox_box_get(&p->ram_para[i], &b);
		if (!dbox_box_ok(&b, p->img_w, p->img_h))
			return -EINVAL;
	}
	return 0;
}

static int dbox_start(struct jz_dbox *dbox, const struct dbox_param *p)
{
	u32 i;
	long left;
	int ret;

	ret = dbox_check_param(dbox, p);
	if (ret) {
		dev_err_ratelimited(dbox->dev, "job rejected: box or picture outside the limits\n");
		return ret;
	}
	if (!p->boxs_num)
		return 0;

	ret = dbox_reset(dbox);
	if (ret) {
		dev_err(dbox->dev, "reset did not finish\n");
		return ret;
	}

	dbox_wr(dbox, DBOX_IMG_WH, p->img_w | p->img_h << 16);
	dbox_wr(dbox, DBOX_STRIDE, p->img_w | p->img_w << 16);
	dbox_wr(dbox, DBOX_COLOR_Y, DBOX_PALETTE_Y);
	dbox_wr(dbox, DBOX_COLOR_U, DBOX_PALETTE_U);
	dbox_wr(dbox, DBOX_COLOR_V, DBOX_PALETTE_V);
	dbox_wr(dbox, DBOX_YB, p->box_pbuf);
	dbox_wr(dbox, DBOX_CB, p->box_pbuf + p->img_w * p->img_h);

	for (i = 0; i < p->boxs_num; i++) {
		struct dbox_box b;

		dbox_box_get(&p->ram_para[i], &b);
		dbox_wr(dbox, DBOX_RAM, b.x | b.y << 12 | (b.w & 0xff) << 24);
		dbox_wr(dbox, DBOX_RAM, b.w >> 8 | b.h << 4 | b.color << 16 |
			b.mode << 18 | b.line_w << 20 | b.line_l << 23);
	}

	/* a late interrupt of a timed-out job must not complete this one */
	reinit_completion(&dbox->done);
	if (p->is_rgba)
		dbox_ctrl_update(dbox, DBOX_IRQ_MASK | DBOX_DONE, DBOX_BGRA);
	else
		dbox_ctrl_update(dbox, DBOX_IRQ_MASK | DBOX_DONE | DBOX_BGRA, 0);
	dbox_ctrl_update(dbox, 0, DBOX_START);

	left = wait_for_completion_interruptible_timeout(&dbox->done,
				msecs_to_jiffies(DBOX_JOB_TIMEOUT_MS));
	if (left > 0)
		return 0;

	dbox_ctrl_update(dbox, 0, DBOX_IRQ_MASK);
	if (dbox_reset(dbox))
		dev_err(dbox->dev, "reset did not finish after an aborted job\n");
	if (left < 0)
		return left;
	dev_err(dbox->dev, "job timed out, ctrl 0x%08x\n", dbox_rd(dbox, DBOX_CTRL));
	return -ETIMEDOUT;
}

/*
 * IOCTL_DBOX_BUF_FLUSH_CACHE: a user address inside libimp's /dev/rmem
 * mapping (see rmem_cache.h) or the driver's own buffer by its kernel
 * address (vaddr_alloc), which is coherent here and needs nothing.
 */
static int dbox_flush(struct jz_dbox *dbox, const struct dbox_flush_cache_para *fc)
{
	unsigned long base = (unsigned long)dbox->pbuf;
	int ret;

	if (dbox->pbuf && fc->addr >= base && fc->addr - base < DBOX_BUF_SIZE &&
	    fc->size <= DBOX_BUF_SIZE - (fc->addr - base))
		return 0;
	ret = rmem_cache_sync_user(fc->addr, fc->size, DMA_BIDIRECTIONAL);
	if (ret)
		dev_warn_ratelimited(dbox->dev,
				     "flush %08x+%x: neither the draw-box buffer nor a user mapping (%d)\n",
				     fc->addr, fc->size, ret);
	return ret;
}

static long dbox_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct jz_dbox *dbox = container_of(filp->private_data, struct jz_dbox, misc);
	void __user *uarg = (void __user *)arg;
	long ret = 0;

	if (_IOC_TYPE(cmd) != JZDBOX_IOC_MAGIC)
		return -ENOTTY;

	switch (cmd) {
	case IOCTL_DBOX_START: {
		struct dbox_param p;

		if (copy_from_user(&p, uarg, sizeof(p)))
			return -EFAULT;
		mutex_lock(&dbox->lock);
		ret = dbox_start(dbox, &p);
		mutex_unlock(&dbox->lock);
		return ret;
	}
	case IOCTL_DBOX_GET_PBUFF: {
		struct dbox_buf_info bi;

		mutex_lock(&dbox->lock);
		if (!dbox->pbuf) {
			dbox->pbuf = dma_alloc_coherent(dbox->dev, DBOX_BUF_SIZE,
							&dbox->pbuf_dma, GFP_KERNEL);
			if (!dbox->pbuf)
				ret = -ENOMEM;
		}
		if (!ret) {
			bi.vaddr_alloc = (u32)(unsigned long)dbox->pbuf;
			bi.paddr = bi.paddr_align = dbox->pbuf_dma;
			bi.size = DBOX_BUF_SIZE;
		}
		mutex_unlock(&dbox->lock);
		if (!ret && copy_to_user(uarg, &bi, sizeof(bi)))
			ret = -EFAULT;
		return ret;
	}
	case IOCTL_DBOX_RES_PBUFF:
		mutex_lock(&dbox->lock);
		if (dbox->pbuf) {
			dma_free_coherent(dbox->dev, DBOX_BUF_SIZE, dbox->pbuf, dbox->pbuf_dma);
			dbox->pbuf = NULL;
		}
		mutex_unlock(&dbox->lock);
		return 0;
	case IOCTL_DBOX_BUF_LOCK:
		ret = wait_for_completion_interruptible_timeout(&dbox->done_buf,
					msecs_to_jiffies(DBOX_JOB_TIMEOUT_MS));
		if (ret < 0)
			return ret;
		return ret ? 0 : -ETIMEDOUT;
	case IOCTL_DBOX_BUF_UNLOCK:
		complete(&dbox->done_buf);
		return 0;
	case IOCTL_DBOX_BUF_FLUSH_CACHE: {
		struct dbox_flush_cache_para fc;

		if (copy_from_user(&fc, uarg, sizeof(fc)))
			return -EFAULT;
		return dbox_flush(dbox, &fc);
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations dbox_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = dbox_ioctl,
};

static irqreturn_t dbox_irq(int irq, void *data)
{
	struct jz_dbox *dbox = data;
	u32 ctrl;

	spin_lock(&dbox->reg_lock);
	ctrl = dbox_rd(dbox, DBOX_CTRL);
	if (!(ctrl & DBOX_DONE)) {
		spin_unlock(&dbox->reg_lock);
		return IRQ_NONE;
	}
	dbox_wr(dbox, DBOX_CTRL, ctrl & ~(DBOX_DONE | DBOX_START | DBOX_RESET));
	spin_unlock(&dbox->reg_lock);

	complete(&dbox->done);
	return IRQ_HANDLED;
}

static int dbox_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct jz_dbox *dbox;
	int ret;

	dbox = devm_kzalloc(dev, sizeof(*dbox), GFP_KERNEL);
	if (!dbox)
		return -ENOMEM;
	dbox->dev = dev;
	mutex_init(&dbox->lock);
	spin_lock_init(&dbox->reg_lock);
	init_completion(&dbox->done);
	init_completion(&dbox->done_buf);
	complete(&dbox->done_buf);
	dbox->have_rmem = !ingenic_rmem_region(&dbox->rmem_base, &dbox->rmem_size);
	if (!dbox->have_rmem && check_addr)
		dev_warn(dev, "no rmem= region: the picture address is not checked\n");

	dbox->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(dbox->base))
		return PTR_ERR(dbox->base);
	dbox->irq = platform_get_irq(pdev, 0);
	if (dbox->irq < 0)
		return dbox->irq;

	dbox->clk = devm_clk_get_enabled(dev, "drawbox");
	if (IS_ERR(dbox->clk))
		return dev_err_probe(dev, PTR_ERR(dbox->clk), "drawbox clock\n");

	ret = dbox_reset(dbox);
	if (ret)
		return dev_err_probe(dev, ret, "reset did not finish\n");
	dbox_ctrl_update(dbox, DBOX_DONE, DBOX_IRQ_MASK);

	ret = devm_request_irq(dev, dbox->irq, dbox_irq, IRQF_SHARED, dev_name(dev), dbox);
	if (ret)
		return ret;

	dbox->misc.minor = MISC_DYNAMIC_MINOR;
	dbox->misc.name = "dbox";
	dbox->misc.fops = &dbox_fops;
	dbox->misc.parent = dev;
	ret = misc_register(&dbox->misc);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, dbox);
	dev_info(dev, "irq %d\n", dbox->irq);
	return 0;
}

static void dbox_remove(struct platform_device *pdev)
{
	struct jz_dbox *dbox = platform_get_drvdata(pdev);

	misc_deregister(&dbox->misc);
	if (dbox->pbuf)
		dma_free_coherent(dbox->dev, DBOX_BUF_SIZE, dbox->pbuf, dbox->pbuf_dma);
}

static struct platform_driver dbox_driver = {
	.probe = dbox_probe,
	.remove = dbox_remove,
	.driver = {
		.name = "jz-dbox",
		.of_match_table = dbox_of_match,
	},
};

int dbox_register(void)
{
	struct device_node *np;
	int ret;

	np = of_find_matching_node(NULL, dbox_of_match);
	if (!np) {
		pr_err("dbox: no ingenic,tNN-drawbox node in the device tree\n");
		return -ENODEV;
	}
	if (!of_device_is_available(np)) {
		ret = ingenic_create_twin(np, "jz-dbox", &dbox_twin);
		if (ret) {
			of_node_put(np);
			return ret;
		}
	}
	of_node_put(np);

	ret = platform_driver_register(&dbox_driver);
	if (ret && dbox_twin) {
		platform_device_unregister(dbox_twin);
		dbox_twin = NULL;
	}
	return ret;
}

void dbox_unregister(void)
{
	platform_driver_unregister(&dbox_driver);
	if (dbox_twin)
		platform_device_unregister(dbox_twin);
}
