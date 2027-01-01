/*
 * Video Class definitions of Tomahawk series SoC.
 *
 * Copyright 2017, <xianghui.shen@ingenic.com>
 *
 * This program is licensed "as is" without any
 * warranty of any kind, whether express or implied.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include "tx-isp-abi.h"

extern int tx_isp_init(void);
extern void tx_isp_exit(void);

static int __init tx_isp_module_init(void)
{
	int ret = tx_isp_abi_init();

	if (ret)
		return ret;
	t32_frame_works_init();
	/* loading is the place to fail: a stream start cannot */
	ret = t32_pool_reserve();
	if (ret)
		goto err_abi;
	ret = tx_isp_init();
	if (ret)
		goto err_pool;
	tx_isp_sinfo_init();
	return 0;

err_pool:
	t32_pool_drain();
err_abi:
	tx_isp_abi_exit();
	return ret;
}

static void __exit tx_isp_module_exit(void)
{
	tx_isp_sinfo_exit();
	tx_isp_exit();
	t32_pool_drain();
	tx_isp_abi_exit();
}

module_init(tx_isp_module_init);
module_exit(tx_isp_module_exit);

MODULE_AUTHOR("Ingenic xhshen");
MODULE_DESCRIPTION("tx isp driver");
MODULE_LICENSE("GPL");
