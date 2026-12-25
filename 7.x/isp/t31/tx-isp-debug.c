#include <linux/debugfs.h>
#include <linux/module.h>
#include <tx-isp-debug.h>
#include <tx-isp-device.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/timekeeping.h>
#include <linux/sched.h>
#include <linux/hrtimer.h>
#include "tx-isp-abi.h"

/* -------------------debugfs interface------------------- */
static int print_level = ISP_WARNING_LEVEL;
module_param(print_level, int, S_IRUGO);
MODULE_PARM_DESC(print_level, "isp print level");

static int isp_clk = 100000000;
module_param(isp_clk, int, S_IRUGO);
MODULE_PARM_DESC(isp_clk, "isp clock freq");

extern int isp_ch0_pre_dequeue_time;
module_param(isp_ch0_pre_dequeue_time, int, S_IRUGO);
MODULE_PARM_DESC(isp_ch0_pre_dequeue_time, "isp pre dequeue time, unit ms");

extern int isp_ch0_pre_dequeue_interrupt_process;
module_param(isp_ch0_pre_dequeue_interrupt_process, int, S_IRUGO);
MODULE_PARM_DESC(isp_ch0_pre_dequeue_interrupt_process, "isp pre dequeue interrupt process");

extern int isp_ch0_pre_dequeue_valid_lines;
module_param(isp_ch0_pre_dequeue_valid_lines, int, S_IRUGO);
MODULE_PARM_DESC(isp_ch0_pre_dequeue_valid_lines, "isp pre dequeue valid lines");

extern int isp_ch1_dequeue_delay_time;
module_param(isp_ch1_dequeue_delay_time, int, S_IRUGO);
MODULE_PARM_DESC(isp_ch1_dequeue_delay_time, "isp pre dequeue time, unit ms");

extern int isp_day_night_switch_drop_frame_num;
module_param(isp_day_night_switch_drop_frame_num, int, S_IRUGO);
MODULE_PARM_DESC(isp_day_night_switch_drop_frame_num, "isp day night switch drop frame number");

extern int isp_memopt;
module_param(isp_memopt, int, S_IRUGO);
MODULE_PARM_DESC(isp_memopt, "isp memory optimize");

int isp_printf(unsigned int level, unsigned char *fmt, ...)
{
	struct va_format vaf;
	va_list args;
	int r = 0;

	if(level >= print_level){
		va_start(args, fmt);

		vaf.fmt = fmt;
		vaf.va = &args;

		r = printk("%pV",&vaf);
		va_end(args);
	}
	return r;
}
EXPORT_SYMBOL(isp_printf);

int get_isp_clk(void)
{
	return isp_clk;
}

void *private_vmalloc(unsigned long size)
{
	void *addr = vmalloc(size);
	if (!addr)
		pr_err("%s: vmalloc(%lu) failed\n", __func__, size);
	return addr;
}

void private_vfree(const void *addr)
{
	vfree(addr);
}

ktime_t private_ktime_set(const long secs, const unsigned long nsecs)
{
	return ktime_set(secs, nsecs);
}

/* ktime_t was a union for the firmware: the caller passes the place for the result */
ktime_t *t31_ktime_set_310(ktime_t *ret, long secs, unsigned long nsecs)
{
	*ret = ktime_set(secs, nsecs);
	return ret;
}

void private_set_current_state(unsigned int state)
{
	__set_current_state(state);
	return;
}


int private_schedule_hrtimeout(ktime_t *ex, const enum hrtimer_mode mode)
{
	return schedule_hrtimeout(ex, mode);
}

#define WORK_DATA_310_STATIC	0xffffffe0u

/*
 * The firmware's static work_structs carry 3.10's WORK_STRUCT_NO_POOL in
 * .data; 7.x would read that as a pool id. Rebuild them on first use,
 * keeping the function the firmware put there.
 */
static void t31_work_reset(struct work_struct *work)
{
	if ((u32)work->data.counter == WORK_DATA_310_STATIC) {
		work_func_t fn = work->func;

		INIT_WORK(work, fn);
	}
}

bool private_schedule_work(struct work_struct *work)
{
	t31_work_reset(work);
	return schedule_work(work);
}

/*
 * The frame work follows the attribute pointer of the active sensor, which the
 * firmware clears when the input is deselected. The interrupts are off by then,
 * but the work they queued last may still be pending or running.
 */
extern struct work_struct fs_work;
extern struct tx_isp_subdev_sensor_ops t31_ispcore_sensor_ops;

static int (*t31_fw_sync_sensor_attr)(struct tx_isp_subdev *sd, void *arg);

static int t31_sync_sensor_attr(struct tx_isp_subdev *sd, void *arg)
{
	if (!arg) {
		t31_work_reset(&fs_work);
		cancel_work_sync(&fs_work);
	}
	return t31_fw_sync_sensor_attr(sd, arg);
}

void t31_frame_works_init(void)
{
	t31_fw_sync_sensor_attr = t31_ispcore_sensor_ops.sync_sensor_attr;
	t31_ispcore_sensor_ops.sync_sensor_attr = t31_sync_sensor_attr;
}

void private_do_gettimeofday(struct timeval *tv)
{
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	tv->tv_sec = ts.tv_sec;
	tv->tv_usec = ts.tv_nsec / NSEC_PER_USEC;
}


/* Must be check the return value */
__must_check int private_get_driver_interface(struct jz_driver_common_interfaces **pfaces)
{
	if(pfaces == NULL)
		return -1;
	*pfaces = get_driver_common_interfaces();
	if(*pfaces && ((*pfaces)->flags_0 != (unsigned int)_printk || (*pfaces)->flags_0 !=(*pfaces)->flags_1)){
		ISP_ERROR("flags = 0x%08x, jzflags = %p,0x%08x", (*pfaces)->flags_0, _printk, (*pfaces)->flags_1);
		return -1;
	}else
		return 0;
}
