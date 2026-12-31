/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The encoder clock is the kernel's: assigned-clock-rates on the avpu node,
 * applied before probe, with the PLL chosen by the clock driver.
 */
#ifndef __AVPU_CLK_H__
#define __AVPU_CLK_H__

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/moduleparam.h>
#include <linux/of.h>

/*
 * For a kernel without the rate on the node: it leaves the boot loader's clock,
 * which can be far above what the encoder takes (1400 MHz seen on a T41).
 */
#define AVPU_SAFE_RATE	400000000

/* not "avpu_clk": existing images pass that with values meant to be ignored */
static unsigned int avpu_rate;
module_param(avpu_rate, uint, 0444);
MODULE_PARM_DESC(avpu_rate, "lower the encoder clock to this rate in Hz, 0 keeps the devicetree's");

static void avpu_init_rate(struct device *dev, struct clk *clk)
{
	unsigned long rate, want, max;
	u32 dt = 0;
	int ret;

	/* the node assigns only this clock; the rate is also its maximum */
	of_property_read_u32(dev->of_node, "assigned-clock-rates", &dt);
	max = dt ?: AVPU_SAFE_RATE;
	want = max;
	if (!dt)
		dev_warn(dev, "no encoder clock rate in the devicetree, using %lu Hz\n",
			 max);

	if (avpu_rate) {
		want = min_t(unsigned long, avpu_rate, max);
		if (want < avpu_rate)
			dev_warn(dev, "avpu_rate %u is above the maximum, using %lu\n",
				 avpu_rate, want);
	}

	if (avpu_rate || !dt) {
		ret = clk_set_rate(clk, want);
		if (ret)
			dev_warn(dev, "cannot set the encoder clock: %d\n", ret);
	}

	rate = clk_get_rate(clk);
	dev_info(dev, "encoder clock %lu Hz%s\n", rate,
		 avpu_rate ? " (overridden by avpu_rate)" : "");
	if (rate < want / 100 * 85)
		dev_warn(dev, "encoder clock is well below the %lu Hz asked for\n",
			 want);
}

#endif
