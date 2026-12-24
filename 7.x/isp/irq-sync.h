/* SPDX-License-Identifier: GPL-2.0 */
/*
 * irq-sync.h - disable_irq() for the ISP firmware, which calls it with a
 * spinlock held and interrupts off
 *
 * disable_irq() waits for the handler and its thread, so it may sleep; with more
 * than one CPU it always does. So only mask the line there, and do the waiting
 * when the same task gives the firmware's lock back.
 */
#ifndef __ISP_IRQ_SYNC_H__
#define __ISP_IRQ_SYNC_H__

#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/interrupt.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/preempt.h>
#include <linux/sched.h>

static struct isp_irq_unsynced {
	struct task_struct *task;
	unsigned int irq;
} isp_irq_unsynced[8];

static atomic_t isp_irq_unsynced_nr = ATOMIC_INIT(0);

static void isp_disable_irq(unsigned int irq)
{
	int i;

	if (!irqs_disabled()) {
		disable_irq(irq);
		return;
	}

	disable_irq_nosync(irq);
	for (i = 0; i < ARRAY_SIZE(isp_irq_unsynced); i++) {
		if (cmpxchg(&isp_irq_unsynced[i].task, NULL, current))
			continue;
		isp_irq_unsynced[i].irq = irq;
		atomic_inc(&isp_irq_unsynced_nr);
		return;
	}
	WARN_ON_ONCE(1);
}

/* after each unlock the firmware does */
static inline void isp_sync_irqs(void)
{
	int i;

	if (likely(!atomic_read(&isp_irq_unsynced_nr)) || irqs_disabled() || in_interrupt())
		return;

	for (i = 0; i < ARRAY_SIZE(isp_irq_unsynced); i++) {
		unsigned int irq;

		if (READ_ONCE(isp_irq_unsynced[i].task) != current)
			continue;
		irq = isp_irq_unsynced[i].irq;
		atomic_dec(&isp_irq_unsynced_nr);
		smp_store_release(&isp_irq_unsynced[i].task, NULL);
		synchronize_irq(irq);
	}
}

#endif
