/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _IPU_DBOX_H_
#define _IPU_DBOX_H_

struct device_node;
struct platform_device;

int dbox_register(void);
void dbox_unregister(void);

/* ipu_main.c: a platform device for a disabled DT node, so its driver can bind */
int ingenic_create_twin(struct device_node *np, const char *name,
			struct platform_device **pdev);

#endif
