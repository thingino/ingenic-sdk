/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The encoder clock is the kernel's: assigned-clock-rates on the avpu node,
 * applied before probe, with the PLL chosen by the clock driver.
 */
#ifndef __AVPU_CLK_H__
#define __AVPU_CLK_H__

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/of.h>

/*
 * For a kernel without the rate on the node: it leaves the boot loader's clock,
 * which can be far above what the encoder takes (1400 MHz seen on a T41).
 */
#define AVPU_SAFE_RATE	400000000

static void avpu_init_rate(struct device *dev, struct clk *clk)
{
	unsigned long rate;
	u32 dt = 0;

	/* the node assigns only this clock; the rate is also its maximum */
	of_property_read_u32(dev->of_node, "assigned-clock-rates", &dt);
	if (!dt) {
		dev_warn(dev, "no encoder clock rate in the devicetree, using %u Hz\n",
			 AVPU_SAFE_RATE);
		if (clk_set_rate(clk, AVPU_SAFE_RATE))
			dev_warn(dev, "cannot set the encoder clock\n");
	}

	rate = clk_get_rate(clk);
	dev_info(dev, "encoder clock %lu Hz\n", rate);
	if (rate < dt / 100 * 85)
		dev_warn(dev, "encoder clock is well below the %u Hz asked for\n",
			 dt);
}

#endif
