/*
 * Video Class definitions of Tomahawk series SoC.
 *
 * Copyright 2017
 *
 * This program is licensed "as is" without any
 * warranty of any kind, whether express or implied.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#include <tx-isp-common.h>

extern int tx_isp_init(void);
extern void tx_isp_exit(void);
extern int tx_isp_sinfo_init(void);
extern void tx_isp_sinfo_exit(void);

extern struct tx_isp_subdev *ispcore_sd;
extern struct work_struct fs_work0, fs_work1, fs_work2, fs_work3;
extern struct work_struct fd_work0, fd_work1, fd_work2, fd_work3;

static struct work_struct * const frame_works[] = {
	&fs_work0, &fs_work1, &fs_work2, &fs_work3,
	&fd_work0, &fd_work1, &fd_work2, &fd_work3,
};

static int (*fw_sync_sensor_attr)(struct tx_isp_subdev *sd, void *arg);

/*
 * The frame works follow the attribute pointer of the active sensor, which the
 * firmware clears when the input is deselected. The interrupts are off by then,
 * but the works they queued last may still be pending or running. Do not flush:
 * a waiting flip would start the stopped sensor again.
 */
static int sync_sensor_attr(struct tx_isp_subdev *sd, void *arg)
{
	int i;

	if (!arg)
		for (i = 0; i < ARRAY_SIZE(frame_works); i++)
			cancel_work_sync(frame_works[i]);
	return fw_sync_sensor_attr(sd, arg);
}

static int __init tx_isp_module_init(void)
{
	int ret = tx_isp_init();
	if (!ret) {
		if (ispcore_sd) {
			fw_sync_sensor_attr = ispcore_sd->ops->sensor->sync_sensor_attr;
			ispcore_sd->ops->sensor->sync_sensor_attr = sync_sensor_attr;
		}
		tx_isp_sinfo_init();
	}
	return ret;
}

static void __exit tx_isp_module_exit(void)
{
	tx_isp_sinfo_exit();
	tx_isp_exit();
}

module_init(tx_isp_module_init);
module_exit(tx_isp_module_exit);

MODULE_AUTHOR("Ingenic xhshen");
MODULE_DESCRIPTION("tx isp driver");
MODULE_LICENSE("GPL");
