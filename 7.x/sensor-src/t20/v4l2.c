// SPDX-License-Identifier: GPL-2.0
/*
 * sensor_v4l2_<soc>: present a V4L2 camera sensor subdev to the T10/T20 tx-isp
 * as its sensor, in place of a vendor sensor module.
 *
 * The sensor is an ordinary V4L2 driver bound to a device tree node (power,
 * clock, reset, register tables, gain steps are its own). The SoC independent
 * half, ../v4l2-shim-core.h, reads its controls and endpoint; this file is the
 * tx-isp side: a struct tx_isp_sensor with a v4l2_subdev the ISP drives the
 * vendor way (core ioctl VIDIOC_ISP_PRIVATE_IOCTL, init, s_stream), which
 * tx-isp's sensor registration picks up in place of creating an i2c client
 * (tx_isp_foreign_sensor_register).
 *
 * The ISP calls the sensor from its interrupt thread (process context), so
 * the control setters may sleep on the I2C bus, as the vendor drivers do.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <media/v4l2-device.h>
#include <tx-isp-common.h>
#include <sensor-common.h>
#include <apical-isp/apical_math.h>

#ifndef LOG2_GAIN_SHIFT
#define LOG2_GAIN_SHIFT	16
#endif

static u32 shim_log2_q16(u32 q10)
{
	return log2_fixed_to_fixed(q10, 10, LOG2_GAIN_SHIFT);
}

static u32 shim_exp2_q10(u32 log2_q16)
{
	return math_exp2(log2_q16, LOG2_GAIN_SHIFT, 10);
}

#include "../v4l2-shim-core.h"

/*
 * All of these are optional overrides: the sensor's name and address come from
 * the bound client, the bus and geometry from its endpoint and controls.
 */
static char *sensor;
module_param(sensor, charp, 0444);
MODULE_PARM_DESC(sensor, "Sensor name libimp registers (default: the i2c client name)");

static int i2c_adapter_nr = -1;
module_param(i2c_adapter_nr, int, 0444);
MODULE_PARM_DESC(i2c_adapter_nr, "i2c adapter number of the V4L2 sensor (default: any)");

static int i2c_addr;
module_param(i2c_addr, int, 0444);
MODULE_PARM_DESC(i2c_addr, "i2c address of the V4L2 sensor (default: the first client with a sensor endpoint)");

static uint chip_id;
module_param(chip_id, uint, 0444);
MODULE_PARM_DESC(chip_id, "Chip id reported to libimp (informational)");

static int apply_delay = 2;
module_param(apply_delay, int, 0444);
MODULE_PARM_DESC(apply_delay, "Frames between a gain/exposure write and its effect");

static int dvp_mode = SENSOR_DVP_HREF_MODE;
module_param(dvp_mode, int, 0444);
MODULE_PARM_DESC(dvp_mode, "DVP timing mode: 0 HREF, 1 HSYNC, 2 SONY");

static bool verbose;
module_param(verbose, bool, 0644);
MODULE_PARM_DESC(verbose, "Log every sensor call and the discovered gain table");

struct v4l2_shim {
	struct tx_isp_sensor sensor;
	struct shim_core core;
	struct i2c_driver name_drv;
	unsigned int pins;
};

#define SHIM_PIN_INIT	BIT(0)
#define SHIM_PIN_STREAM	BIT(1)

static struct v4l2_shim *shim;
static const char *sensor_name;

static unsigned int shim_alloc_again(unsigned int isp_gain, unsigned char shift,
				     unsigned int *sensor_again)
{
	unsigned int t = shim_core_gain_token(&shim->core, isp_gain);

	*sensor_again = t;

	return shim->core.gain_log2[t];
}

static unsigned int shim_alloc_dgain(unsigned int isp_gain, unsigned char shift,
				     unsigned int *sensor_dgain)
{
	*sensor_dgain = 0;

	return 0;
}

static void shim_refresh_attr(struct v4l2_shim *s)
{
	struct tx_isp_sensor_attribute *attr = &s->sensor.attr;
	struct shim_core *c = &s->core;

	shim_core_refresh(c);
	attr->total_width = c->hts;
	attr->total_height = c->vts;
	attr->min_integration_time = 1;
	attr->min_integration_time_native = c->min_it;
	attr->max_integration_time_native = c->max_it;
	attr->integration_time_limit = c->max_it;
	attr->max_integration_time = c->max_it;
	attr->one_line_expr_in_us = c->one_line_us;
	s->sensor.video.fps = c->fps;
}

static void shim_sync(struct v4l2_shim *s)
{
	struct v4l2_subdev *sd = &s->sensor.sd;
	struct tx_isp_notify_argument arg;

	shim_refresh_attr(s);
	arg.value = (int)&s->sensor.video;
	sd->v4l2_dev->notify(sd, TX_ISP_NOTIFY_SYNC_VIDEO_IN, &arg);
}

static void shim_fill_video(struct v4l2_shim *s)
{
	struct tx_isp_video_in *video = &s->sensor.video;
	struct shim_core *c = &s->core;

	video->mbus.width = c->width;
	video->mbus.height = c->height;
	video->mbus.code = c->code;
	video->mbus.field = V4L2_FIELD_NONE;
	video->mbus.colorspace = V4L2_COLORSPACE_SRGB;
	video->vi_max_width = c->width;
	video->vi_max_height = c->height;
}

/*
 * The ISP keeps the subdev and calls into it while it is initialised or
 * streaming, and does not hold the module: an rmmod then crashed the ISP.
 */
static void shim_pin(struct v4l2_shim *s, unsigned int bit, bool on)
{
	unsigned int old = s->pins;

	s->pins = on ? old | bit : old & ~bit;
	if (!old && s->pins)
		__module_get(THIS_MODULE);
	else if (old && !s->pins)
		module_put(THIS_MODULE);
}

static int shim_init(struct v4l2_subdev *sd, u32 enable)
{
	struct v4l2_shim *s = container_of(sd, struct v4l2_shim, sensor.sd);
	int ret;

	if (!enable) {
		shim_pin(s, SHIM_PIN_INIT, false);
		return ISP_SUCCESS;
	}

	ret = shim_core_read_format(&s->core);
	if (ret)
		return ret;

	shim_fill_video(s);
	shim_sync(s);
	shim_pin(s, SHIM_PIN_INIT, true);

	return 0;
}

static int shim_reset(struct v4l2_subdev *sd, u32 val)
{
	return 0;
}

static int shim_s_power(struct v4l2_subdev *sd, int on)
{
	return 0;
}

static int shim_stream(struct v4l2_shim *s, int enable)
{
	int ret = shim_core_s_stream(&s->core, enable);

	if (!ret)
		shim_pin(s, SHIM_PIN_STREAM, enable);

	return ret;
}

static int shim_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct v4l2_shim *s = container_of(sd, struct v4l2_shim, sensor.sd);

	return shim_stream(s, enable);
}

static long shim_private_ioctl(struct v4l2_shim *s, struct isp_private_ioctl *ctrl)
{
	struct shim_core *c = &s->core;
	int ret = 0;

	if (verbose)
		pr_info("sensor_v4l2: private ioctl %d value %d\n", ctrl->cmd, ctrl->value);

	switch (ctrl->cmd) {
	case TX_ISP_PRIVATE_IOCTL_SENSOR_INT_TIME:
		ret = v4l2_ctrl_s_ctrl(c->exposure, ctrl->value);
		break;
	case TX_ISP_PRIVATE_IOCTL_SENSOR_AGAIN:
		ret = shim_core_set_gain(c, ctrl->value);
		break;
	case TX_ISP_PRIVATE_IOCTL_SENSOR_FPS:
		ret = shim_core_set_fps(c, ctrl->value);
		if (!ret)
			shim_sync(s);
		break;
	case TX_ISP_PRIVATE_IOCTL_SENSOR_RESIZE:
		shim_sync(s);
		break;
	case TX_ISP_PRIVATE_IOCTL_SUBDEV_PREPARE_CHANGE:
		ret = shim_stream(s, 0);
		break;
	case TX_ISP_PRIVATE_IOCTL_SUBDEV_FINISH_CHANGE:
		ret = shim_stream(s, 1);
		break;
	default:
		/* DGAIN, BLACK_LEVEL, WDR: this core has no use for them */
		break;
	}

	if (ret)
		pr_warn("sensor_v4l2: private ioctl %d failed: %d\n", ctrl->cmd, ret);

	/* the vendor drivers report success whatever the sensor said */
	return 0;
}

static long shim_ioctl(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	struct v4l2_shim *s = container_of(sd, struct v4l2_shim, sensor.sd);

	switch (cmd) {
	case VIDIOC_ISP_PRIVATE_IOCTL:
		return shim_private_ioctl(s, arg);
	case TX_ISP_SENSOR_IOCTL_CHIP_IDENT:
		/* the V4L2 driver probed the chip when it bound */
		return 0;
	default:
		return -1;
	}
}

static const struct v4l2_subdev_core_ops shim_core_ops = {
	.reset = shim_reset,
	.init = shim_init,
	.s_power = shim_s_power,
	.ioctl = shim_ioctl,
};

static const struct v4l2_subdev_video_ops shim_video_ops = {
	.s_stream = shim_s_stream,
};

static const struct v4l2_subdev_ops shim_ops = {
	.core = &shim_core_ops,
	.video = &shim_video_ops,
};

static void shim_fill_dvp(struct v4l2_shim *s)
{
	struct tx_isp_dvp_bus *dvp = &s->sensor.attr.dvp;
	struct v4l2_mbus_config_parallel *p = &s->core.ep.bus.parallel;
	unsigned int width = p->bus_width;
	bool high = p->data_shift >= 2;

	dvp->mode = dvp_mode;
	if (width <= 8)
		dvp->gpio = high ? DVP_PA_HIGH_8BIT : DVP_PA_LOW_8BIT;
	else if (width == 10)
		dvp->gpio = high ? DVP_PA_HIGH_10BIT : DVP_PA_LOW_10BIT;
	else
		dvp->gpio = DVP_PA_12BIT;

	dvp->polar.hsync_polar = (p->flags & V4L2_MBUS_HSYNC_ACTIVE_LOW) ?
				 DVP_POLARITY_LOW : DVP_POLARITY_DEFAULT;
	dvp->polar.vsync_polar = (p->flags & V4L2_MBUS_VSYNC_ACTIVE_LOW) ?
				 DVP_POLARITY_LOW : DVP_POLARITY_DEFAULT;
	dvp->blanking.hblanking = 0;
	dvp->blanking.vblanking = 0;
}

static int shim_fill_attr(struct v4l2_shim *s)
{
	struct tx_isp_sensor_attribute *attr = &s->sensor.attr;
	struct shim_core *c = &s->core;

	attr->name = sensor_name;
	attr->chip_id = chip_id;
	attr->cbus_type = TX_SENSOR_CONTROL_INTERFACE_I2C;
	attr->cbus_mask = V4L2_SBUS_MASK_SAMPLE_8BITS | V4L2_SBUS_MASK_ADDR_8BITS;
	attr->cbus_device = c->client->addr;
	attr->max_again = c->gain_log2[c->n_gains - 1];
	attr->max_dgain = 0;
	attr->integration_time_apply_delay = apply_delay;
	attr->again_apply_delay = apply_delay;
	attr->dgain_apply_delay = 0;
	attr->sensor_ctrl.alloc_again = shim_alloc_again;
	attr->sensor_ctrl.alloc_dgain = shim_alloc_dgain;

	switch (c->ep.bus_type) {
	case V4L2_MBUS_PARALLEL:
	case V4L2_MBUS_BT656:
		attr->dbus_type = TX_SENSOR_DATA_INTERFACE_DVP;
		shim_fill_dvp(s);
		break;
	case V4L2_MBUS_CSI2_DPHY:
		attr->dbus_type = TX_SENSOR_DATA_INTERFACE_MIPI;
		attr->mipi.lans = c->ep.bus.mipi_csi2.num_data_lanes;
		attr->mipi.clk = c->ep.nr_of_link_frequencies ?
				 div_u64(c->ep.link_frequencies[0] * 2, HZ_PER_MHZ) : 0;
		break;
	default:
		pr_err("sensor_v4l2: unsupported bus type %d\n", c->ep.bus_type);
		return -EINVAL;
	}

	return 0;
}

static int __init shim_module_init(void)
{
	struct v4l2_shim *s;
	struct v4l2_subdev *sd;
	int ret;

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;

	ret = shim_core_bind(&s->core, i2c_adapter_nr, i2c_addr, NULL);
	if (ret)
		goto err_free;

	sensor_name = sensor ?: s->core.client->name;
	ret = shim_fill_attr(s);
	if (ret)
		goto err_unbind;

	shim_fill_video(s);
	s->sensor.video.attr = &s->sensor.attr;
	shim_refresh_attr(s);
	shim = s;

	sd = &s->sensor.sd;
	v4l2_subdev_init(sd, &shim_ops);
	sd->owner = THIS_MODULE;
	sd->entity.function = MEDIA_ENT_F_CAM_SENSOR;
	strscpy(sd->name, sensor_name, sizeof(sd->name));
	v4l2_set_subdevdata(sd, s->core.client);
	/* the ISP reads its struct tx_isp_sensor back as the hostdata */
	v4l2_set_subdev_hostdata(sd, &s->sensor);

	/* sinfo wants an i2c_driver for the sensor's name; it is never registered */
	s->name_drv.driver.name = sensor_name;
	tx_isp_sinfo_driver_add(&s->name_drv, s->core.client->addr, THIS_MODULE);

	ret = tx_isp_foreign_sensor_register(s->core.client->adapter->nr, s->core.client->addr, sd);
	if (ret)
		goto err_sinfo;
	tx_isp_sinfo_sensor_bind(sd, THIS_MODULE);

	if (verbose) {
		unsigned int i;

		for (i = 0; i < s->core.n_gains; i++)
			pr_info("sensor_v4l2: gain[%u] q10 %u log2 %u\n", i,
				s->core.gain_q10[i], s->core.gain_log2[i]);
	}
	pr_info("sensor_v4l2: %s: %ux%u, %u gain steps up to %u.%03ux, exposure %lld..%lld, %u fps\n",
		dev_name(&s->core.client->dev), s->core.width, s->core.height,
		s->core.n_gains, s->core.gain_q10[s->core.n_gains - 1] / 1024,
		(s->core.gain_q10[s->core.n_gains - 1] % 1024) * 1000 / 1024,
		s->core.exposure->minimum, s->core.exposure->maximum,
		s->core.fps >> 16);

	return 0;

err_sinfo:
	tx_isp_sinfo_driver_del(&s->name_drv);
err_unbind:
	shim_core_unbind(&s->core);
	shim = NULL;
err_free:
	kfree(s);

	return ret;
}

static void __exit shim_module_exit(void)
{
	struct v4l2_shim *s = shim;

	tx_isp_foreign_sensor_unregister(&s->sensor.sd);
	tx_isp_sinfo_sensor_unbind(&s->sensor.sd, THIS_MODULE);
	tx_isp_sinfo_driver_del(&s->name_drv);
	shim_core_unbind(&s->core);
	kfree(s);
}

module_init(shim_module_init);
module_exit(shim_module_exit);

MODULE_DESCRIPTION("V4L2 camera sensor subdev as the T10/T20 tx-isp sensor");
MODULE_LICENSE("GPL");
