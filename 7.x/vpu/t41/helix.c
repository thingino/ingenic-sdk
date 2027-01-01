#include <linux/module.h>
#include <linux/mm.h>
#include <linux/syscalls.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>

#include "soc_vpu.h"
#include "helix.h"

#include "soc_vpu_t41.h"

//#define DUMP_HELIX_REG

struct jz_vpu_helix {
	struct vpu          vpu;
	char                name[16];
	int                 irq;
	void __iomem        *iomem;
	struct clk          *clk;
	struct clk          *ivdc_gate;
	struct clk          *ahb1_gate;
	enum jz_vpu_status  vpu_status;
	struct completion   done;
	bool                wedged;		/* no stop ack: core not touched */
	bool                ivdc_failed;	/* an IVDC job timed out */
	bool                irq_on;		/* IRQ enabled (open, not wedged) */
	spinlock_t          slock;
	struct mutex        mutex;
	pid_t               owner_pid;
	unsigned int        status;
	unsigned int        bslen;
	void __iomem        *cpm;
	void __iomem        *ivdc;
	unsigned int        cmpx;
};

#define CPM_OPCR	0x24
#define CPM_SRBC0	0xc4
#define OPCR_IDLE	(0x1 << 31)

#define cpm_inl(vpu, off)		readl((vpu)->cpm + (off))
#define cpm_outl(vpu, val, off)		writel((val), (vpu)->cpm + (off))
#define cpm_set_bit(vpu, bit, off)	cpm_outl(vpu, cpm_inl(vpu, off) | BIT(bit), off)
#define cpm_clear_bit(vpu, bit, off)	cpm_outl(vpu, cpm_inl(vpu, off) & ~BIT(bit), off)

/*
 * The CPM stop ack says the Helix has no bus transfer outstanding.  While a
 * transfer hangs (a job that reads its picture from the IVDC and never gets
 * it), any access to the Helix registers stalls the CPU for good and the
 * watchdog resets the SoC; the CPM request itself is safe.  So: ask for the
 * stop, wait for the ack with interrupts enabled, and touch neither the
 * registers nor the soft reset without the ack.  The request stays set on
 * return.  Only the Helix bits of SRBC0 are changed (read-modify-write each
 * time, no snapshot kept across the sleeps).
 *
 * Bound: 200 ms.  The vendor busy-waited 0x7fff x 20 us (about 655 ms, at
 * open with a spinlock held); a hung IVDC read never acks, a healthy core
 * acks at once and the loop returns on the first read.
 */
#define HELIX_STOP_ACK_TIMEOUT_US	200000

static unsigned int stop_ack_max_us;
module_param(stop_ack_max_us, uint, 0444);
MODULE_PARM_DESC(stop_ack_max_us, "longest CPM stop ack wait seen since load (us)");

static bool helix_stop_ack(struct jz_vpu_helix *vpu)
{
	ktime_t start = ktime_get();
	ktime_t end = ktime_add_us(start, HELIX_STOP_ACK_TIMEOUT_US);
	unsigned int us;
	bool ack;

	might_sleep();
	cpm_set_bit(vpu, CPM_HELIX_STP, CPM_SRBC0);
	for (;;) {
		/* the time first: a late wakeup still gets one more read */
		bool late = ktime_after(ktime_get(), end);

		ack = cpm_inl(vpu, CPM_SRBC0) & BIT(CPM_HELIX_ACK);
		if (ack || late)
			break;
		usleep_range(20, 50);
	}
	if (ack) {
		us = ktime_us_delta(ktime_get(), start);
		if (us > stop_ack_max_us) {
			stop_ack_max_us = us;
			if (us > 1000)
				dev_info(vpu->vpu.dev, "stop ack after %u us\n", us);
		}
	}
	return ack;
}

static void helix_irq_on(struct jz_vpu_helix *vpu)
{
	if (!vpu->irq_on) {
		vpu->irq_on = true;
		enable_irq(vpu->irq);
	}
}

/* No stop ack: drop the request, mark the core wedged, mask its IRQ. */
static void helix_wedge(struct jz_vpu_helix *vpu)
{
	cpm_clear_bit(vpu, CPM_HELIX_STP, CPM_SRBC0);
	vpu->wedged = true;
	if (vpu->irq_on) {
		vpu->irq_on = false;
		disable_irq(vpu->irq);
	}
}

/*
 * After the stop ack: soft-reset pulse with the stop request dropped (the
 * vendor bit order), then SR low.  A wedged core is usable again.
 */
static void helix_soft_reset(struct jz_vpu_helix *vpu)
{
	cpm_outl(vpu, (cpm_inl(vpu, CPM_SRBC0) & ~BIT(CPM_HELIX_STP)) |
		 BIT(CPM_HELIX_SR), CPM_SRBC0);
	cpm_clear_bit(vpu, CPM_HELIX_SR, CPM_SRBC0);
	if (vpu->wedged) {
		vpu->wedged = false;
		if (vpu->vpu_status == VPU_STATUS_OPEN)
			helix_irq_on(vpu);
	}
}

static long vpu_reset(struct device *dev)
{
	struct jz_vpu_helix *vpu = dev_get_drvdata(dev);

	if (!helix_stop_ack(vpu)) {
		dev_warn(vpu->vpu.dev, "[%d:%d] wait stop ack timeout, no reset\n",
			 current->tgid, current->pid);
		helix_wedge(vpu);
		return -EIO;
	}
	helix_soft_reset(vpu);

	return 0;
}

/* called without a spinlock: the reset may sleep */
static long vpu_open(struct device *dev)
{
	struct jz_vpu_helix *vpu = dev_get_drvdata(dev);
	unsigned long slock_flag = 0;
	long ret;

	if (cpm_inl(vpu, CPM_OPCR) & OPCR_IDLE)
		return -EBUSY;

	/* prepared at probe, only the gates toggle */
	clk_enable(vpu->clk);
	clk_enable(vpu->ahb1_gate);
	clk_enable(vpu->ivdc_gate);

	/* no stop ack: the core is hung, do not use it */
	ret = vpu_reset(dev);
	if (ret < 0) {
		clk_disable(vpu->clk);
		clk_disable(vpu->ivdc_gate);
		clk_disable(vpu->ahb1_gate);
		return ret;
	}

	spin_lock_irqsave(&vpu->slock, slock_flag);

	__asm__ __volatile__ (
			"mfc0  $2, $16,  7   \n\t"
			"ori   $2, $2, 0x340 \n\t"
			"andi  $2, $2, 0x3ff \n\t"
			"mtc0  $2, $16,  7  \n\t"
			"nop                  \n\t" : : : "$2");

	vpu->ivdc_failed = false;
	helix_irq_on(vpu);
	vpu->vpu_status = VPU_STATUS_OPEN;
	vpu->bslen = 0;
	spin_unlock_irqrestore(&vpu->slock, slock_flag);
	while(try_wait_for_completion(&vpu->done));

	dev_dbg(dev, "[%d:%d] open\n", current->tgid, current->pid);

	return 0;
}

static long vpu_release(struct device *dev)
{
	struct jz_vpu_helix *vpu = dev_get_drvdata(dev);
	unsigned long slock_flag = 0;

	spin_lock_irqsave(&vpu->slock, slock_flag);
	if (vpu->irq_on) {
		vpu->irq_on = false;
		disable_irq_nosync(vpu->irq);
	}

	__asm__ __volatile__ (
			"mfc0  $2, $16,  7   \n\t"
			"andi  $2, $2, 0xbf \n\t"
			"mtc0  $2, $16,  7  \n\t"
			"nop                  \n\t" : : : "$2");

	cpm_clear_bit(vpu, CPM_HELIX_SR, CPM_SRBC0);

	vpu->done.done = 0;
	vpu->vpu_status = VPU_STATUS_CLOSE;
	spin_unlock_irqrestore(&vpu->slock, slock_flag);

	clk_disable(vpu->clk);
	clk_disable(vpu->ivdc_gate);
	clk_disable(vpu->ahb1_gate);

	dev_dbg(dev, "[%d:%d] close\n", current->tgid, current->pid);

	return 0;
}

#ifdef DUMP_HELIX_REG
void dump_helix_state(struct jz_vpu_helix *vpu, unsigned int base, unsigned int len)
{
	unsigned int i;
	for(i = 0; i <= len; i++) {
		printk("addr:0x%x, state:0x%x\n", base + (i << 2), vpu_readl(vpu, base + (i << 2)));
	}
}

void helix_show_internal_state(struct jz_vpu_helix *vpu)
{
	unsigned int cfgc_base = 0;
	unsigned int vdma_base = 0x10000;
	unsigned int efe_base = 0x40000;
	unsigned int vmau_base = 0x80000;
	unsigned int sde_base = 0x90000;

	printk("----------------helix_show_internal_state start------------\n");
	//CFGC
	printk("-----------CFGC_REG----------\n");
	dump_helix_state(vpu, cfgc_base, 32);

	//VDMA
	printk("-----------VDMA_REG-----------\n");
	dump_helix_state(vpu, vdma_base, 3);

	//EFE
	printk("-----------EFE_REG------------\n");
	dump_helix_state(vpu, efe_base, 15);

	//VMAU
	printk("-----------VMAU_REG------------\n");
	dump_helix_state(vpu, vmau_base, 31);

	//SDE
	printk("-----------SDE_REG-------------\n");
	dump_helix_state(vpu, sde_base, 7);
	printk("----------------helix_show_internal_state end------------\n");
}
#endif

/*
 * Steps after a timed-out job that read from the IVDC (VPU1 port, frame
 * type 3), before the stop ack is asked for:
 *   0x01  IVDC 0x88 = 0, 0x90 = 0 (VPU1 start and run FIFO)
 *   0x02  IVDC 0x84 = 0
 *   0x04  if there is no stop ack after that: IVDC 0x00 = 3 (block reset,
 *         as libimp does at init) and ask again.  This resets the whole
 *         IVDC, not only its VPU1 side: it ends the hung read, but a
 *         concurrent H.264/H.265 encoder that takes its picture from the
 *         IVDC (VPU0) loses its IVDC setup too and gets no IVDC frames
 *         until its user sets the IVDC up again (stream restart).
 *         Encoders that read from memory are not affected.
 * Read-only at run time, for tests.
 */
#define IVDC_TMO_VPU1_STOP	0x01
#define IVDC_TMO_REG84		0x02
#define IVDC_TMO_BLOCK_RESET	0x04

static unsigned int ivdc_timeout_steps = IVDC_TMO_VPU1_STOP | IVDC_TMO_REG84 |
					 IVDC_TMO_BLOCK_RESET;
module_param(ivdc_timeout_steps, uint, 0444);
MODULE_PARM_DESC(ivdc_timeout_steps, "steps after a timed-out IVDC (VPU1) job, see helix.c");

/* Status and pointer registers only: 0x7c is a done-FIFO entry that a read may pop. */
static void helix_ivdc_log(struct jz_vpu_helix *vpu, const char *what)
{
	void __iomem *ivdc = vpu->ivdc;

	dev_warn(vpu->vpu.dev, "ivdc %s: 44=%x 80=%x 88=%x 90=%x 94=%x\n",
		 what, readl(ivdc + 0x44), readl(ivdc + 0x80),
		 readl(ivdc + IVDC_START), readl(ivdc + IVDC_FIFO_START),
		 readl(ivdc + 0x94));
}

/*
 * Recovery of a failed job.  Registers of the Helix are read and the core is
 * reset only once the stop ack came; otherwise it is marked wedged and left
 * alone (jobs fail with -EIO until a later reset gets the ack).  The IVDC
 * steps run only for a job that did not end.
 */
static void helix_timeout_recover(struct jz_vpu_helix *vpu,
				  const struct channel_node *cnode,
				  bool timed_out)
{
	bool ivdc = timed_out && cnode->frame_type == FRAME_TYPE_IVDC;
	bool ack;

	if (ivdc) {
		vpu->ivdc_failed = true;
		helix_ivdc_log(vpu, "timeout");
		if (ivdc_timeout_steps & IVDC_TMO_VPU1_STOP) {
			writel(0, vpu->ivdc + IVDC_START);
			writel(0, vpu->ivdc + IVDC_FIFO_START);
		}
		if (ivdc_timeout_steps & IVDC_TMO_REG84)
			writel(0, vpu->ivdc + 0x84);
	}
	ack = helix_stop_ack(vpu);
	if (!ack && ivdc && (ivdc_timeout_steps & IVDC_TMO_BLOCK_RESET)) {
		cpm_clear_bit(vpu, CPM_HELIX_STP, CPM_SRBC0);
		writel(3, vpu->ivdc);
		dev_warn(vpu->vpu.dev, "no stop ack: IVDC block reset\n");
		ack = helix_stop_ack(vpu);
	}
	if (ivdc)
		helix_ivdc_log(vpu, ack ? "released" : "still hung");
	if (!ack) {
		helix_wedge(vpu);
		dev_warn(vpu->vpu.dev, "no stop ack: Helix left alone (no register access, no reset)\n");
		return;
	}
	dev_warn(vpu->vpu.dev, "vpu_stat = %x\n", vpu_readl(vpu, REG_SCH_STAT));
	dev_warn(vpu->vpu.dev, "vdma_task = %x\n", vpu_readl(vpu, REG_VDMA_TASKST));
#ifdef DUMP_HELIX_REG
	dev_info(vpu->vpu.dev, "------%s(%d)helix_show_internal_state start------\n", __func__, __LINE__);
	helix_show_internal_state(vpu);
	dev_info(vpu->vpu.dev, "------%s(%d)helix_show_internal_state end------\n", __func__, __LINE__);
#endif
	helix_soft_reset(vpu);
}

static long vpu_start(struct device *dev, const struct channel_node * const cnode)
{
	struct jz_vpu_helix *vpu = dev_get_drvdata(dev);
	unsigned long flags;

	/*
	 * A hung core is not touched; a reset with the ack clears it.  Every
	 * job path resets first, so this is a second line of defence.
	 */
	if (vpu->wedged)
		return -EIO;
	/*
	 * After an IVDC job timed out, the IVDC is reset or hung: IVDC jobs
	 * fail until the next open (a new user sets the IVDC up again);
	 * memory jobs still run.
	 */
	if (cnode->frame_type == FRAME_TYPE_IVDC && vpu->ivdc_failed) {
		dev_warn_ratelimited(vpu->vpu.dev, "IVDC job refused after an IVDC timeout\n");
		return -EIO;
	}
	//struct channel_list *clist = list_entry(cnode->clist, struct channel_list, list);

#ifdef DUMP_HELIX_REG
	dev_info(vpu->vpu.dev, "------%s(%d)helix_show_internal_state start------\n", __func__, __LINE__);
	helix_show_internal_state(vpu);
	dev_info(vpu->vpu.dev, "------%s(%d)helix_show_internal_state end------\n", __func__, __LINE__);
#endif

	/* the core was reset: drop what an abandoned job left behind */
	spin_lock_irqsave(&vpu->slock, flags);
	reinit_completion(&vpu->done);
	vpu->bslen = 0;
	vpu->status = 0;
	vpu->cmpx = 0;
	spin_unlock_irqrestore(&vpu->slock, flags);

    vpu_writel(vpu, REG_SCH_GLBC, SCH_GLBC_HIAXI | SCH_INTE_RESERR | SCH_INTE_ACFGERR
            | SCH_INTE_BSERR | SCH_INTE_ENDF);

/*	vpu_writel(vpu, REG_VDMA_TASKRG, VDMA_ACFG_DHA(cnode->dma_addr)
			| VDMA_ACFG_RUN);
*/
	if (cnode->frame_type == FRAME_TYPE_IVDC) {
		/* IVDC direct mode: the IVDC feeds the JPEG core, start its FIFO then the IVDC */
		writel(1, vpu->ivdc + IVDC_FIFO_START);
		writel(1, vpu->ivdc + IVDC_START);
	}
	vpu_writel(vpu, REG_VDMA_TASKRG_T21, VDMA_ACFG_DHA(cnode->dma_addr)
			| VDMA_ACFG_RUN);
	dev_dbg(vpu->vpu.dev, "[%d:%d] start vpu\n", current->tgid, current->pid);

	return 0;
}

/*
 * A killed user does not stop the job in its bus read: it gets this long to
 * end by itself (a picture from the IVDC takes one sensor frame), then it is
 * handled as a hung one.  Stopping the core in a running IVDC read gave no
 * stop ack and left it dead until the reboot (Lu-Fi/openimp#2659).
 */
#define HELIX_KILL_GRACE_MS	100

static long vpu_wait_complete(struct device *dev, struct channel_node * const cnode)
{
	long ret = 0, bsreadcnt = 3;
	struct jz_vpu_helix *vpu = dev_get_drvdata(dev);

	ret = wait_for_completion_killable_timeout(&vpu->done, msecs_to_jiffies(cnode->mdelay));
	if (ret == -ERESTARTSYS)
		ret = wait_for_completion_timeout(&vpu->done, msecs_to_jiffies(HELIX_KILL_GRACE_MS));
	if ((ret > 0) && (cnode->codecdir == HWJPEGDEC)) {
		vpu->bslen = vpu_readl(vpu, REG_JPGC_MCUS);
		vpu->cmpx = 0;
	}
	/* the T41 helix is a JPEG core only */
	while ((bsreadcnt-- > 0) && (ret > 0) && (vpu->bslen == 0)) {
		if (cnode->codecdir == HWJPEGENC) {
			vpu->bslen = vpu_readl(vpu, REG_JPGC_STAT) & 0xffffff;
			vpu->cmpx = 0;
		}
		if (vpu->bslen == 0) {
			msleep(2);
			continue;
		}
	}
	if ((ret > 0) && vpu->bslen) {
		ret = 0;
		dev_dbg(vpu->vpu.dev, "[%d:%d] wait complete finish\n", current->tgid, current->pid);
	} else {
		/* the first line goes out before any register access */
		dev_warn(dev, "[%d:%d] wait_for_completion %s (frame type %d)\n",
			 current->tgid, current->pid,
			 ret ? "done, no length" : "timeout", cnode->frame_type);
		helix_timeout_recover(vpu, cnode, ret == 0);
		ret = -1;
	}
	cnode->output_len = vpu->bslen;
	cnode->status = vpu->status;
	cnode->cmpx = vpu->cmpx;

	//dev_info(dev, "[file:%s,fun:%s,line:%d] ret = %ld, status = %x, bslen = %d, cnode->cmpx=%d\n", __FILE__, __func__, __LINE__, ret, cnode->status, cnode->output_len, cnode->cmpx);

	return ret;
}

static long vpu_suspend(struct device *dev)
{
	return 0;
}

static long vpu_resume(struct device *dev)
{
	return 0;
}

static struct vpu_ops vpu_ops = {
	.owner		= THIS_MODULE,
	.open		= vpu_open,
	.release	= vpu_release,
	.start_vpu	= vpu_start,
	.wait_complete	= vpu_wait_complete,
	.reset		= vpu_reset,
	.suspend	= vpu_suspend,
	.resume		= vpu_resume,
};

static irqreturn_t vpu_interrupt(int irq, void *dev)
{
	struct jz_vpu_helix *vpu = dev;
	unsigned int vpu_stat;

	vpu_stat = vpu_readl(vpu,REG_SCH_STAT);
	spin_lock(&vpu->slock);
	CLEAR_VPU_BIT(vpu, REG_SCH_GLBC, SCH_INTE_MASK);
	if(vpu_stat) {
		if(vpu_stat & SCH_STAT_ENDFLAG) {
			if(vpu_stat & SCH_STAT_JPGEND) {
				dev_dbg(vpu->vpu.dev, "JPG successfully done!\n");
				vpu->bslen = vpu_readl(vpu, REG_JPGC_STAT) & 0xffffff;
				vpu->cmpx = 0;
				CLEAR_VPU_BIT(vpu,REG_JPGC_STAT,JPGC_STAT_ENDF);
			}
			vpu->status = vpu_stat;
			complete(&vpu->done);
		} else {
			check_vpu_status(SCH_STAT_ORESERR, "out fo resolution error!\n");
			check_vpu_status(SCH_STAT_BSERR, "BS error!\n");
			check_vpu_status(SCH_STAT_ACFGERR, "ACFG error!\n");
			vpu->bslen = 0;
			vpu->status = vpu_stat;
			vpu->cmpx = 0;
		}
	}

	spin_unlock(&vpu->slock);

	return IRQ_HANDLED;
}

static int vpu_probe(struct platform_device *pdev)
{
	int ret;
	struct resource *regs;
	struct device_node *cgu, *np;
	struct jz_vpu_helix *vpu;

	vpu = kzalloc(sizeof(struct jz_vpu_helix), GFP_KERNEL);
	if (!vpu)
		return -ENOMEM;

	vpu->vpu.vpu_id = VPU_HELIX_ID | 1;
	vpu->vpu.idx = 0;
	snprintf(vpu->name, sizeof(vpu->name), "helix%d", vpu->vpu.idx);

	vpu->irq = platform_get_irq(pdev, 0);
	if (vpu->irq < 0) {
		dev_err(&pdev->dev, "get irq failed\n");
		ret = vpu->irq;
		goto err_free;
	}

	regs = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!regs) {
		dev_err(&pdev->dev, "No iomem resource\n");
		ret = -ENXIO;
		goto err_free;
	}

	vpu->iomem = ioremap(regs->start, resource_size(regs));
	if (!vpu->iomem) {
		dev_err(&pdev->dev, "ioremap failed\n");
		ret = -ENXIO;
		goto err_free;
	}

	/* SRBC0 (reset) and OPCR (idle) are CPM registers, the CGU node's window */
	cgu = of_find_compatible_node(NULL, NULL, "ingenic,t41-cgu");
	vpu->cpm = cgu ? of_iomap(cgu, 0) : NULL;
	of_node_put(cgu);
	if (!vpu->cpm) {
		dev_err(&pdev->dev, "no CPM registers\n");
		ret = -ENXIO;
		goto err_iomem;
	}

	/* the IVDC (FRAME_TYPE_IVDC jobs start it) is the ISP's block: map it, do not claim it */
	np = of_find_compatible_node(NULL, NULL, "ingenic,t41-ivdc");
	vpu->ivdc = np ? of_iomap(np, 0) : NULL;
	of_node_put(np);
	if (!vpu->ivdc) {
		dev_err(&pdev->dev, "no IVDC registers\n");
		ret = -ENXIO;
		goto err_cpm;
	}

	vpu->ahb1_gate = devm_clk_get(&pdev->dev, "ahb1");
	if (IS_ERR(vpu->ahb1_gate)) {
		ret = PTR_ERR(vpu->ahb1_gate);
		goto err_ivdc;
	}
	vpu->ivdc_gate = devm_clk_get(&pdev->dev, "ivdc");
	if (IS_ERR(vpu->ivdc_gate)) {
		ret = PTR_ERR(vpu->ivdc_gate);
		goto err_ivdc;
	}
	vpu->clk = devm_clk_get(&pdev->dev, "jpeg");
	if (IS_ERR(vpu->clk)) {
		ret = PTR_ERR(vpu->clk);
		goto err_ivdc;
	}
	/*
	 * Gated per open as in the vendor driver, which also forced the AHB1
	 * (ISPA) rate to 500 MHz: the ISP module owns that rate here.
	 */
	ret = clk_prepare(vpu->ahb1_gate);
	if (ret)
		goto err_ivdc;
	ret = clk_prepare(vpu->ivdc_gate);
	if (ret)
		goto err_ahb1;
	ret = clk_prepare(vpu->clk);
	if (ret)
		goto err_ivdc_gate;

	spin_lock_init(&vpu->slock);
	mutex_init(&vpu->mutex);
	init_completion(&vpu->done);

	ret = request_irq(vpu->irq, vpu_interrupt, 0, vpu->name, vpu);
	if (ret < 0) {
		dev_err(&pdev->dev, "request_irq failed\n");
		goto err_clk;
	}
	disable_irq_nosync(vpu->irq);

	vpu->vpu_status = VPU_STATUS_CLOSE;
	vpu->vpu.dev = &pdev->dev;
	vpu->vpu.ops = &vpu_ops;
	platform_set_drvdata(pdev, vpu);

	ret = vpu_register(&vpu->vpu.vlist);
	if (ret < 0) {
		dev_err(&pdev->dev, "vpu_register failed\n");
		goto err_irq;
	}

	return 0;

err_irq:
	free_irq(vpu->irq, vpu);
err_clk:
	clk_unprepare(vpu->clk);
err_ivdc_gate:
	clk_unprepare(vpu->ivdc_gate);
err_ahb1:
	clk_unprepare(vpu->ahb1_gate);
err_ivdc:
	iounmap(vpu->ivdc);
err_cpm:
	iounmap(vpu->cpm);
err_iomem:
	iounmap(vpu->iomem);
err_free:
	kfree(vpu);
	return ret;
}

static void vpu_remove(struct platform_device *dev)
{
	struct jz_vpu_helix *vpu = platform_get_drvdata(dev);

	vpu_unregister(&vpu->vpu.vlist);
	free_irq(vpu->irq, vpu);
	clk_unprepare(vpu->clk);
	clk_unprepare(vpu->ivdc_gate);
	clk_unprepare(vpu->ahb1_gate);
	iounmap(vpu->ivdc);
	iounmap(vpu->cpm);
	iounmap(vpu->iomem);
	kfree(vpu);
}

static const struct of_device_id helix_of_match[] = {
	{ .compatible = "ingenic,t41-helix" },
	{ }
};
MODULE_DEVICE_TABLE(of, helix_of_match);

static struct platform_driver jz_vpu_driver = {
	.probe		= vpu_probe,
	.remove		= vpu_remove,
	.driver		= {
		.name		= "helix",
		.of_match_table	= helix_of_match,
	},
};


/* soc_channel_init() needs one registered vpu, so the platform driver goes first */
static int __init vpu_init(void)
{
	int ret = platform_driver_register(&jz_vpu_driver);

	if (ret)
		return ret;
	ret = soc_channel_init();
	if (ret)
		platform_driver_unregister(&jz_vpu_driver);
	return ret;
}

static void __exit vpu_exit(void)
{
	soc_channel_exit();
	platform_driver_unregister(&jz_vpu_driver);
}

module_init(vpu_init);
module_exit(vpu_exit);

MODULE_DESCRIPTION("T41 VPU helix (JPEG) driver");
MODULE_AUTHOR("Justin <ptkang@ingenic.cn>");
MODULE_LICENSE("GPL v2");
