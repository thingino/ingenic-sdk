// SPDX-License-Identifier: GPL-2.0
/*
 * sensor_v4l2_<soc>: present a V4L2 camera sensor subdev to the tx-isp as
 * its sensor, in place of a vendor sensor module.
 *
 * The sensor is an ordinary V4L2 driver bound to a device tree node (power,
 * clock, reset, register tables and gain steps are its own). The SoC
 * independent half, v4l2-shim-core.h, finds it, reads its controls and
 * endpoint and learns its gain steps; this file is the tx-isp side for the
 * SoCs whose sensors are a struct tx_isp_subdev: the T21, T23, T30, T31, T32,
 * T33, T40 and T41. The T10 and T20 ISP, whose sensors are real V4L2
 * subdevs, has its own glue in t20/v4l2.c on the same core.
 *
 * The per-SoC <soc>/v4l2.c defines SHIM_SOC_<SOC> and includes this file.
 * The ISP generations differ in a few places, each marked by the
 * SHIM_* switches below:
 *
 *   T21 T23 T31  3.10/4.4 firmware behind the adapter's i2c client twin: int
 *                arguments, V4L2 bus formats, a pdev twin for the subdev.
 *   T30          source ISP, no twin: it asks tx_isp_foreign_sensor_register()
 *                for a registered subdev by adapter and address.
 *   T32 T33      5.15 firmware: initarg/sensor_value arguments, TISP_*
 *                formats, attribute fields as {value,min,max,delay} items, no
 *                exported log2/exp2.
 *   T40 T41      4.4.94 firmware of the same ABI as T32/T33 but with the old
 *                attribute layout and tisp_* math exports.
 *
 * One instance per sensor client, in the order of their endpoints' reg (the
 * board's slot, then the I2C bus). Only the T23 multi-sensor firmware
 * (CONFIG_MULTI_SENSOR) takes two: the second registers as <name>s1, which
 * is what libimp asks for with IMPVI_SEC; every other build binds the first client only. The frame sync of such a pair is the
 * sensor drivers' (the master and the slave write their own registers), the
 * ISP's fsync callback has nothing left to do.
 *
 * The firmware calls the sensor from its frame-start work item or interrupt
 * thread (process context), so the V4L2 control setters may sleep on the
 * I2C bus right there, as the vendor drivers do.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <tx-isp-common.h>
#include <sensor-common.h>

#if defined(SHIM_SOC_T23) && defined(CONFIG_MULTI_SENSOR)
#define SHIM_MULTI_SENSOR	/* the firmware that runs a frame synchronised pair */
#endif
#if defined(SHIM_SOC_T21) || defined(SHIM_SOC_T23) || defined(SHIM_SOC_T31)
#define SHIM_PRIVATE_DRIVER	/* the firmware wants private_driver_get_interface() */
#endif
#if defined(SHIM_SOC_T32) || defined(SHIM_SOC_T33) || defined(SHIM_SOC_T40) || defined(SHIM_SOC_T41)
#define SHIM_INITARG		/* initarg/sensor_value arguments, TISP_* formats, real platform_device */
#endif
#if defined(SHIM_SOC_T32) || defined(SHIM_SOC_T33)
#define SHIM_ITEMS		/* attribute and fps fields are {value,min,max,delay} items */
#endif
#if defined(SHIM_SOC_T40) || defined(SHIM_SOC_T41)
#define SHIM_XB2
#include <fix-point-calc.h>
#endif
#ifdef SHIM_SOC_T30
#define SHIM_FOREIGN_SENSOR	/* no i2c twin: the ISP looks the subdev up by adapter and address */
#else
#include "tx-isp-abi.h"
#endif

#ifdef SHIM_ITEMS
#define SHIM_OWN_MATH		/* the firmware exports no log2/exp2 */
#endif

#ifdef SHIM_INITARG
#define SHIM_SBUS_SAMPLE8	TISP_SBUS_MASK_SAMPLE_8BITS
#define SHIM_SBUS_ADDR8		TISP_SBUS_MASK_ADDR_8BITS
#define SHIM_SBUS_ADDR16	TISP_SBUS_MASK_ADDR_16BITS
typedef struct tx_isp_initarg *shim_arg_t;
#define SHIM_ENABLE(a)		((a)->enable)
#define SHIM_ARG(arg)		(((struct tx_isp_sensor_value *)(arg))->value)
#define SHIM_MBUS_FIELD_NONE	TISP_FIELD_NONE
#define SHIM_MBUS_SRGB		TISP_COLORSPACE_SRGB
#else
#define SHIM_SBUS_SAMPLE8	V4L2_SBUS_MASK_SAMPLE_8BITS
#define SHIM_SBUS_ADDR8		V4L2_SBUS_MASK_ADDR_8BITS
#define SHIM_SBUS_ADDR16	V4L2_SBUS_MASK_ADDR_16BITS
typedef int shim_arg_t;
#define SHIM_ENABLE(a)		(a)
#define SHIM_ARG(arg)		(*(int *)(arg))
#define SHIM_MBUS_FIELD_NONE	V4L2_FIELD_NONE
#define SHIM_MBUS_SRGB		V4L2_COLORSPACE_SRGB
#endif

/* the platform device the subdev is initialised from: the twin firmwares want their own layout */
#if defined(SHIM_SOC_T21) || defined(SHIM_SOC_T31)
#define SHIM_PDEV_T		struct tx_isp_pdev310
#elif defined(SHIM_SOC_T23)
#define SHIM_PDEV_T		struct tx_isp_pdev44
#else
#define SHIM_PDEV_T		struct platform_device
#endif

/* T21 and T30 have no digital gain path to schedule: the vendor drivers report no delay */
#if defined(SHIM_SOC_T21) || defined(SHIM_SOC_T30)
#define SHIM_DGAIN_DELAY	0
#else
#define SHIM_DGAIN_DELAY	apply_delay
#endif

/* the CSI and sensor mode fields of the MIPI bus, and data_type, exist from the T23 up */
#if !defined(SHIM_SOC_T21) && !defined(SHIM_SOC_T30)
#define SHIM_MIPI_SC
#endif

#ifndef LOG2_GAIN_SHIFT
#define LOG2_GAIN_SHIFT	16
#endif

#if defined(SHIM_OWN_MATH)
/*
 * 2^(i/256) in Q30, built at bind time by repeated multiplication with
 * 2^(1/256); linear interpolation between entries is good to ~1e-6.
 */
#define SHIM_EXP_STEPS		256
#define SHIM_ROOT2_256_Q30	1076666216ull	/* 2^(1/256) * 2^30 */
static u32 shim_exp_tab[SHIM_EXP_STEPS + 1];

static void shim_exp_tab_init(void)
{
	unsigned int i;

	shim_exp_tab[0] = 1u << 30;
	for (i = 1; i <= SHIM_EXP_STEPS; i++)
		shim_exp_tab[i] = (u32)(((u64)shim_exp_tab[i - 1] * SHIM_ROOT2_256_Q30 + (1ull << 29)) >> 30);
	/* the table closes on 2.0 exactly */
	shim_exp_tab[SHIM_EXP_STEPS] = 1u << 31;
}

static u32 shim_exp2_q10(u32 log2_q16)
{
	u32 n = log2_q16 >> 16, f = log2_q16 & 0xffff;
	u32 i = f >> 8, r = f & 0xff;
	u64 m = shim_exp_tab[i] + (((u64)(shim_exp_tab[i + 1] - shim_exp_tab[i]) * r) >> 8);

	/* m is Q30 in [1,2): scale to Q10 with the integer part of the exponent */
	return (u32)(((m << n) + (1ull << 19)) >> 20);
}

static u32 shim_log2_q16(u32 q10)
{
	unsigned int n, lo = 0, hi = SHIM_EXP_STEPS;
	u64 m;
	u32 frac;

	if (!q10)
		return 0;
	n = fls(q10) - 1;
	/* mantissa in Q30, [1,2) */
	m = n >= 30 ? (u64)q10 >> (n - 30) : (u64)q10 << (30 - n);
	while (hi - lo > 1) {
		unsigned int mid = (lo + hi) / 2;

		if (shim_exp_tab[mid] <= m)
			lo = mid;
		else
			hi = mid;
	}
	frac = (lo << 8) + div64_u64((m - shim_exp_tab[lo]) << 8,
				     shim_exp_tab[lo + 1] - shim_exp_tab[lo]);

	/* log2(q10 / 1024) in Q16 */
	return ((n - 10) << 16) + frac;
}
#else
/* the firmware's own fixed point math, so the gain handed back is the one it asks for */
#ifdef SHIM_XB2
#define shim_fw_log2		tisp_log2_fixed_to_fixed
#define shim_fw_exp2		tisp_math_exp2
#else
#define shim_fw_log2		private_log2_fixed_to_fixed
#define shim_fw_exp2		private_math_exp2
#endif

static u32 shim_log2_q16(u32 q10)
{
	return shim_fw_log2(q10, 10, LOG2_GAIN_SHIFT);
}

static u32 shim_exp2_q10(u32 log2_q16)
{
	return shim_fw_exp2(log2_q16, LOG2_GAIN_SHIFT, 10);
}
#endif

#include "v4l2-shim-core.h"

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

static uint gain_db;
module_param(gain_db, uint, 0444);
MODULE_PARM_DESC(gain_db, "Unit of the sensor's gain control in 0.01 dB (default 0: linear Q10)");

static uint chip_id;
module_param(chip_id, uint, 0444);
MODULE_PARM_DESC(chip_id, "Chip id reported to libimp (informational)");

#ifdef SHIM_XB2
#define SHIM_DEF_ADDR_BITS	16
#else
#define SHIM_DEF_ADDR_BITS	8
#endif
static int reg_addr_bits = SHIM_DEF_ADDR_BITS;
module_param(reg_addr_bits, int, 0444);
MODULE_PARM_DESC(reg_addr_bits, "Register address width of the sensor, 8 or 16 (reported to the firmware)");

/* the T40 and T41 vendor modules default to 1, and their tx-isp refuses a flip request without it */
#ifdef SHIM_XB2
static int shvflip = 1;
#else
static int shvflip;
#endif
module_param(shvflip, int, 0444);
MODULE_PARM_DESC(shvflip, "Sensor HV flip: 1 enables the flip interface of the ISP (XB2: default 1)");

static int apply_delay = 2;
module_param(apply_delay, int, 0444);
MODULE_PARM_DESC(apply_delay, "Frames between a gain/exposure write and its effect");

/*
 * The vendor drivers of some sensors (the os02n10 pair) leave the sensor
 * streaming from the end of their init table, so it already runs when the ISP
 * starts the receiver, and the ISP never starts the second sensor of a pair
 * itself. 1 starts the sensor when the ISP initialises it.
 */
#ifdef SHIM_MULTI_SENSOR
static int stream_at_init = 1;
#else
static int stream_at_init;
#endif
module_param(stream_at_init, int, 0444);
MODULE_PARM_DESC(stream_at_init, "Start the sensor's stream when the ISP initialises it, not when it starts the stream");

static uint mbus_code;
module_param(mbus_code, uint, 0444);
MODULE_PARM_DESC(mbus_code, "Ask the sensor driver for this media bus code (default: its own)");

static bool mipi_sony;
module_param(mipi_sony, bool, 0444);
MODULE_PARM_DESC(mipi_sony, "Use the CSI PHY mode the vendor drivers of Sony sensors name SONY_MODE");

static uint mipi_ob;
module_param(mipi_ob, uint, 0444);
MODULE_PARM_DESC(mipi_ob, "Optical black lines the sensor sends before the active ones: the CSI frame is that much taller and the ISP crops them");

static bool mipi_settle_adapt = true;
module_param(mipi_settle_adapt, bool, 0444);
MODULE_PARM_DESC(mipi_settle_adapt, "Let the CSI PHY measure the sensor's HS settle time (the vendor drivers of some sensors, the SOI ones among them, turn it off)");

static int mipi_clk;
module_param(mipi_clk, int, 0444);
MODULE_PARM_DESC(mipi_clk, "MIPI clock in Mbit/s for the CSI PHY (0: 2 x link frequency)");

#ifdef SHIM_SOC_T21
static int dvp_mode = SENSOR_DVP_HREF_MODE;
module_param(dvp_mode, int, 0444);
MODULE_PARM_DESC(dvp_mode, "DVP timing mode: 0 HREF, 1 HSYNC, 2 SONY");
#endif

#ifdef SHIM_MULTI_SENSOR
static int fsync_mode = TX_ISP_SENSOR_FSYNC_MODE_MS_REALTIME_MISPLACE;
module_param(fsync_mode, int, 0444);
MODULE_PARM_DESC(fsync_mode, "ISP frame sync mode of a sensor pair (the vendor drivers' default, 3)");
#endif

static uint expo_calls, expo_us_max, expo_us_avg, expo_slow;
module_param(expo_slow, uint, 0444);
MODULE_PARM_DESC(expo_slow, "AE events slower than 1 ms");
module_param(expo_calls, uint, 0444);
MODULE_PARM_DESC(expo_calls, "EXPO, INT_TIME and AGAIN events handled");
module_param(expo_us_max, uint, 0444);
MODULE_PARM_DESC(expo_us_max, "Longest AE event, in us");
module_param(expo_us_avg, uint, 0444);
MODULE_PARM_DESC(expo_us_avg, "Moving average of the AE events, in us");

static bool verbose;
module_param(verbose, bool, 0644);
MODULE_PARM_DESC(verbose, "Log every sensor call and the discovered gain table");

struct v4l2_shim {
	struct tx_isp_sensor sensor;	/* first: the ISP reads it back as the subdev's hostdata */
	struct shim_core core;
	struct i2c_driver name_drv;
	unsigned int pins;
	char name[32];			/* what libimp registers the sensor as */
	unsigned int idx;		/* 0: primary, 1: <name>s1 */
};

#define SHIM_PIN_INIT	BIT(0)
#define SHIM_PIN_STREAM	BIT(1)

#define shim_of(sd)	container_of(sd, struct v4l2_shim, sensor.sd)

/*
 * One instance per sensor client: two on the T23 multi-sensor firmware (a
 * frame synchronised pair behind the MIPI switch), one everywhere else. The
 * second registers as <name>s1, as the vendor's second sensor module does.
 */
#ifdef SHIM_MULTI_SENSOR
#define SHIM_MAX_SENSORS	2
#else
#define SHIM_MAX_SENSORS	1
#endif
static struct v4l2_shim *shims[SHIM_MAX_SENSORS];
static unsigned int n_shims;

static unsigned int shim_alloc_again_of(struct v4l2_shim *s, unsigned int isp_gain,
					unsigned int *sensor_again)
{
	unsigned int t = shim_core_gain_token(&s->core, isp_gain);

	*sensor_again = t;

	return s->core.gain_log2[t];
}

/* the firmware's callback has no context: one function per instance */
#define SHIM_ALLOC_AGAIN(n)							\
static unsigned int shim_alloc_again##n(unsigned int isp_gain,			\
					 unsigned char shift,			\
					 unsigned int *sensor_again)		\
{										\
	return shim_alloc_again_of(shims[n], isp_gain, sensor_again);		\
}
SHIM_ALLOC_AGAIN(0)
#if SHIM_MAX_SENSORS > 1
SHIM_ALLOC_AGAIN(1)
#endif

static unsigned int (*const shim_alloc_again_fn[SHIM_MAX_SENSORS])(unsigned int,
		unsigned char, unsigned int *) = {
	shim_alloc_again0,
#if SHIM_MAX_SENSORS > 1
	shim_alloc_again1,
#endif
};

/* no digital gain: the ISP supplies what the sensor's steps do not reach */
static unsigned int shim_alloc_dgain(unsigned int isp_gain, unsigned char shift,
				     unsigned int *sensor_dgain)
{
	*sensor_dgain = 0;

	return 0;
}

static void shim_refresh_attr(struct v4l2_shim *s)
{
	struct tx_isp_sensor_attribute *attr = &s->sensor.attr;
	struct tx_isp_video_in *video = &s->sensor.video;
	struct shim_core *c = &s->core;

	shim_core_refresh(c);
	attr->total_width = c->hts;
	attr->total_height = c->vts;
#ifdef SHIM_ITEMS
	/* one_line_expr_in_us is the firmware's to compute here */
	attr->integration_time.min = c->min_it;
	attr->integration_time.max = c->max_it;
	video->fps.value = c->fps;
	video->fps.max = c->fps_max;
#else
	attr->min_integration_time = 1;
	attr->min_integration_time_native = c->min_it;
	attr->max_integration_time_native = c->max_it;
	attr->integration_time_limit = c->max_it;
	attr->max_integration_time = c->max_it;
	attr->one_line_expr_in_us = c->one_line_us;
	video->fps = c->fps;
#ifdef SHIM_SOC_T41
	/* libimp's frame rate bounds; the vendor drivers use 5 fps as the floor */
	video->max_fps = c->fps;
	video->min_fps = 5 << 16 | 1;
#endif
#endif
}

static int shim_sync_attr(struct v4l2_shim *s)
{
	shim_refresh_attr(s);

	return tx_isp_call_subdev_notify(&s->sensor.sd, TX_ISP_EVENT_SYNC_SENSOR_ATTR,
					 &s->sensor.video);
}

#ifdef SHIM_INITARG
/* the firmware's own mbus code enum, not the media bus one */
static u32 shim_mbus_code(u32 code)
{
	switch (code) {
	case MEDIA_BUS_FMT_SGBRG10_1X10: return TISP_VI_FMT_SGBRG10_1X10;
	case MEDIA_BUS_FMT_SGRBG10_1X10: return TISP_VI_FMT_SGRBG10_1X10;
	case MEDIA_BUS_FMT_SRGGB10_1X10: return TISP_VI_FMT_SRGGB10_1X10;
#ifdef SHIM_XB2
	case MEDIA_BUS_FMT_SBGGR8_1X8: return TISP_VI_FMT_SBGGR8_1X8;
	case MEDIA_BUS_FMT_SGBRG8_1X8: return TISP_VI_FMT_SGBRG8_1X8;
	case MEDIA_BUS_FMT_SGRBG8_1X8: return TISP_VI_FMT_SGRBG8_1X8;
	case MEDIA_BUS_FMT_SRGGB8_1X8: return TISP_VI_FMT_SRGGB8_1X8;
	case MEDIA_BUS_FMT_SBGGR12_1X12: return TISP_VI_FMT_SBGGR12_1X12;
	case MEDIA_BUS_FMT_SGBRG12_1X12: return TISP_VI_FMT_SGBRG12_1X12;
	case MEDIA_BUS_FMT_SGRBG12_1X12: return TISP_VI_FMT_SGRBG12_1X12;
	case MEDIA_BUS_FMT_SRGGB12_1X12: return TISP_VI_FMT_SRGGB12_1X12;
#endif
	default: return TISP_VI_FMT_SBGGR10_1X10;
	}
}
#else
#define shim_mbus_code(code)	(code)
#endif

static void shim_fill_video(struct v4l2_shim *s)
{
	struct tx_isp_video_in *video = &s->sensor.video;
	struct shim_core *c = &s->core;

	video->mbus.width = c->width;
	video->mbus.height = c->height;
	video->mbus.code = shim_mbus_code(c->code);
	video->mbus.field = SHIM_MBUS_FIELD_NONE;
	video->mbus.colorspace = SHIM_MBUS_SRGB;
	video->vi_max_width = c->width;
	video->vi_max_height = c->height;
}

static int shim_g_chip_ident(struct tx_isp_subdev *sd, struct tx_isp_chip_ident *chip)
{
	if (chip) {
		strscpy(chip->name, shim_of(sd)->name, sizeof(chip->name));
		chip->ident = chip_id;
		chip->revision = "v4l2";
	}

#ifdef SHIM_XB2
	{
		struct tx_isp_sensor_register_info *info = &shim_of(sd)->sensor.info;

		/* the CSI controller the board wired the sensor to; libimp passes it in */
		shim_of(sd)->sensor.attr.mipi.index = info->video_interface == TISP_SENSOR_VI_MIPI_CSI1;
		if (verbose)
			pr_info("sensor_v4l2: register info: interface %d mclk %d rst %d boot %d\n",
				info->video_interface, info->mclk, info->rst_gpio, info->default_boot);
	}
#endif

	return 0;
}

/*
 * The ISP keeps the subdev and calls into it until it lets the sensor go, and
 * does not pin the module itself: an rmmod while the ISP is initialised or
 * streaming left it with a freed subdev (Oops in the ISP).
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

static int shim_stream(struct v4l2_shim *s, bool enable)
{
	int ret = shim_core_s_stream(&s->core, enable);

	if (!ret)
		shim_pin(s, SHIM_PIN_STREAM, enable);

#ifdef SHIM_ITEMS
	if (!ret)
		s->sensor.video.state = enable ? TX_ISP_MODULE_RUNNING : TX_ISP_MODULE_INIT;
#endif

	return ret;
}

static int shim_init(struct tx_isp_subdev *sd, shim_arg_t arg)
{
	struct v4l2_shim *s = shim_of(sd);
	int ret;

	if (verbose)
		pr_info("sensor_v4l2: %s init %d\n", s->name, SHIM_ENABLE(arg));

#ifdef SHIM_ITEMS
	if (!SHIM_ENABLE(arg)) {
		s->sensor.video.state = TX_ISP_MODULE_DEINIT;
		if (stream_at_init)
			shim_stream(s, false);
		shim_pin(s, SHIM_PIN_INIT, false);
		return ISP_SUCCESS;
	}
#else
	if (!SHIM_ENABLE(arg)) {
		if (stream_at_init)
			shim_stream(s, false);
		shim_pin(s, SHIM_PIN_INIT, false);
		return ISP_SUCCESS;
	}
#endif

	ret = shim_core_read_format(&s->core);
	if (ret)
		return ret;
	shim_fill_video(s);
#ifdef SHIM_ITEMS
	s->sensor.video.state = TX_ISP_MODULE_DEINIT;
#endif

	ret = shim_sync_attr(s);
	if (!ret)
		shim_pin(s, SHIM_PIN_INIT, true);
	if (!ret && stream_at_init)
		ret = shim_stream(s, true);

	return ret;
}

/* the V4L2 driver reset and probed the chip when it bound */
static int shim_reset(struct tx_isp_subdev *sd, shim_arg_t arg)
{
	return 0;
}

static int shim_s_stream(struct tx_isp_subdev *sd, shim_arg_t arg)
{
	if (verbose)
		pr_info("sensor_v4l2: %s s_stream %d\n", shim_of(sd)->name, SHIM_ENABLE(arg));

	return shim_stream(shim_of(sd), SHIM_ENABLE(arg));
}

/*
 * A flip can change the Bayer order (the driver says so in its format): tell
 * the ISP. hflip/vflip are the controls' new values.
 */
static int shim_set_flip(struct v4l2_shim *s, int hflip, int vflip)
{
	struct shim_core *c = &s->core;
	u32 old = c->code;
	int ret;

	/* the firmware repeats this event every frame: nothing to do unless it changes */
	if ((!c->hflip || c->hflip->cur.val == !!hflip) &&
	    (!c->vflip || c->vflip->cur.val == !!vflip))
		return 0;

	ret = shim_core_set_flip(c, hflip, vflip);
	if (ret)
		return ret;
	ret = shim_core_read_format(c);
	if (ret)
		return ret;
	if (c->code != old) {
		s->sensor.video.mbus.code = shim_mbus_code(c->code);
		s->sensor.video.mbus_change = 1;
	}

	return shim_sync_attr(s);
}

/*
 * The vflip event: the T21 firmware sends a boolean for the vertical flip,
 * every frame; elsewhere it is a pair of bits, 1 horizontal and 2 vertical.
 * Either way the flip is written when it changes.
 */
static int shim_flip_event(struct v4l2_shim *s, int val)
{
#ifdef SHIM_SOC_T21
	return shim_set_flip(s, s->core.hflip ? s->core.hflip->cur.val : 0, !!val);
#else
	return shim_set_flip(s, val & 1, !!(val & 2));
#endif
}

static int shim_set_fps(struct v4l2_shim *s, int fps)
{
	int ret = shim_core_set_fps(&s->core, fps);

	if (verbose)
		pr_info("sensor_v4l2: fps %d -> vts %u (vblank %lld..%lld) fps %u\n", fps,
			s->core.vts, s->core.vblank->minimum, s->core.vblank->maximum,
			s->core.fps >> 16);

	return ret ?: shim_sync_attr(s);
}

#ifdef SHIM_ITEMS
static int shim_set_hvflip(struct v4l2_shim *s, struct tx_isp_hvflip_par *par)
{
	int ret;

	par->drop_frame = 2;
	par->reset = 0;
	ret = shim_flip_event(s, par->hvflip);
	if (!ret)
		s->sensor.video.hvflip_mode = par->hvflip;

	return ret;
}
#endif

static int shim_ioctl_one(struct v4l2_shim *s, unsigned int cmd, void *arg)
{
	struct shim_core *c = &s->core;

	switch (cmd) {
#ifndef SHIM_SOC_T30
	case TX_ISP_EVENT_SENSOR_EXPO:
		return arg ? shim_core_set_expo(c, SHIM_ARG(arg)) : 0;
#endif
	case TX_ISP_EVENT_SENSOR_INT_TIME:
		return arg ? v4l2_ctrl_s_ctrl(c->exposure, SHIM_ARG(arg)) : 0;
	case TX_ISP_EVENT_SENSOR_AGAIN:
		return arg ? shim_core_set_gain(c, SHIM_ARG(arg)) : 0;
	case TX_ISP_EVENT_SENSOR_FPS:
		return arg ? shim_set_fps(s, SHIM_ARG(arg)) : 0;
#ifdef SHIM_ITEMS
	case TX_ISP_EVENT_SENSOR_HVFLIP:
		return arg ? shim_set_hvflip(s, (struct tx_isp_hvflip_par *)(long)SHIM_ARG(arg)) : 0;
#else
	case TX_ISP_EVENT_SENSOR_VFLIP:
		return arg ? shim_flip_event(s, SHIM_ARG(arg)) : 0;
#endif
	case TX_ISP_EVENT_SENSOR_RESIZE:
		return shim_sync_attr(s);
	case TX_ISP_EVENT_SENSOR_PREPARE_CHANGE:
		return shim_stream(s, false);
	case TX_ISP_EVENT_SENSOR_FINISH_CHANGE:
		return shim_stream(s, true);
	default:
		/* DGAIN, BLACK_LEVEL, WDR: a linear sensor without digital gain has no use for them */
		return 0;
	}
}

#ifdef SHIM_ITEMS
#define SHIM_FLIP_EVENT	TX_ISP_EVENT_SENSOR_HVFLIP
#else
#define SHIM_FLIP_EVENT	TX_ISP_EVENT_SENSOR_VFLIP
#endif

static int shim_ioctl(struct tx_isp_subdev *sd, unsigned int cmd, void *arg)
{
	struct v4l2_shim *s = shim_of(sd);
	bool ae = cmd == TX_ISP_EVENT_SENSOR_INT_TIME || cmd == TX_ISP_EVENT_SENSOR_AGAIN;
	bool expo = false;
	ktime_t t0;
	int ret;

#ifndef SHIM_SOC_T30
	expo = cmd == TX_ISP_EVENT_SENSOR_EXPO;
#endif
	ae |= expo;
	t0 = ae ? ktime_get() : 0;

	/* every frame brings an EXPO and a flip event: not worth a line */
	if (verbose && !expo && cmd != SHIM_FLIP_EVENT)
		pr_info("sensor_v4l2: ioctl 0x%x arg %d\n", cmd, arg ? SHIM_ARG(arg) : -1);

	ret = shim_ioctl_one(s, cmd, arg);
	if (ret)
		pr_warn("sensor_v4l2: event 0x%x failed: %d\n", cmd, ret);

	if (ae) {
		u32 us = ktime_to_us(ktime_sub(ktime_get(), t0));

		expo_us_avg = (expo_us_avg * min(expo_calls, 63u) + us) /
			      (min(expo_calls, 63u) + 1);
		expo_us_max = max(expo_us_max, us);
		expo_calls++;
		if (us > 1000)
			expo_slow++;
	}

	return ret;
}

static struct tx_isp_subdev_core_ops shim_core_ops = {
	.g_chip_ident = shim_g_chip_ident,
	.reset = shim_reset,
	.init = shim_init,
};

static struct tx_isp_subdev_video_ops shim_video_ops = {
	.s_stream = shim_s_stream,
};

#ifdef SHIM_MULTI_SENSOR
/*
 * The sensor drivers program the pair's frame sync themselves; the master
 * starts it once the ISP's receiver runs, as the vendor driver does here
 */
static int shim_fsync(struct tx_isp_subdev *sd, struct tx_isp_sensor_fsync *fsync)
{
	struct shim_core *c = &shim_of(sd)->core;

	if (verbose)
		pr_info("sensor_v4l2: %s fsync place %d call %d\n", shim_of(sd)->name,
			fsync->place, fsync->call_index);
	if (fsync->place != TX_ISP_SENSOR_FSYNC_PLACE_STREAMON_AFTER || fsync->call_index || !c->fsync_start)
		return 0;

	return v4l2_ctrl_s_ctrl(c->fsync_start, 1);
}
#endif

static struct tx_isp_subdev_sensor_ops shim_sensor_ops = {
	.ioctl = shim_ioctl,
#ifdef SHIM_MULTI_SENSOR
	.fsync = shim_fsync,
#endif
};

static struct tx_isp_subdev_ops shim_ops = {
	.core = &shim_core_ops,
	.video = &shim_video_ops,
	.sensor = &shim_sensor_ops,
};

static u64 shim_dma_mask = ~(u64)0;
#if defined(SHIM_SOC_T21) || defined(SHIM_SOC_T31) || defined(SHIM_SOC_T23)
#define SHIM_PDEV_INIT {						\
	.id = -1,							\
	.dma_mask = &shim_dma_mask,					\
	.coherent_dma_mask = 0xffffffff,				\
	.num_resources = 0,						\
}
#else
#define SHIM_PDEV_INIT {						\
	.id = -1,							\
	.dev = {							\
		.dma_mask = &shim_dma_mask,				\
		.coherent_dma_mask = 0xffffffff,			\
	},								\
	.num_resources = 0,						\
}
#endif
/* the subdev keeps its platform device: one each */
static SHIM_PDEV_T shim_pdev[SHIM_MAX_SENSORS] = {
	SHIM_PDEV_INIT,
#if SHIM_MAX_SENSORS > 1
	SHIM_PDEV_INIT,
#endif
};

#ifdef SHIM_MIPI_SC
static int shim_csi_fmt(u32 code)
{
	switch (code) {
	case MEDIA_BUS_FMT_SBGGR8_1X8:
	case MEDIA_BUS_FMT_SGBRG8_1X8:
	case MEDIA_BUS_FMT_SGRBG8_1X8:
	case MEDIA_BUS_FMT_SRGGB8_1X8:
		return TX_SENSOR_RAW8;
	case MEDIA_BUS_FMT_SBGGR12_1X12:
	case MEDIA_BUS_FMT_SGBRG12_1X12:
	case MEDIA_BUS_FMT_SGRBG12_1X12:
	case MEDIA_BUS_FMT_SRGGB12_1X12:
		return TX_SENSOR_RAW12;
	default:
		return TX_SENSOR_RAW10;
	}
}
#endif

#ifdef SHIM_SOC_T21
static void shim_fill_dvp(struct v4l2_shim *s)
{
	struct tx_isp_dvp_bus *dvp = &s->sensor.attr.dvp;
	struct v4l2_mbus_config_parallel *p = &s->core.ep.bus.parallel;
	bool high = p->data_shift >= 2;

	dvp->mode = dvp_mode;
	if (p->bus_width <= 8)
		dvp->gpio = high ? DVP_PA_HIGH_8BIT : DVP_PA_LOW_8BIT;
	else if (p->bus_width == 10)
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
#endif

static int shim_fill_bus(struct v4l2_shim *s)
{
	struct tx_isp_sensor_attribute *attr = &s->sensor.attr;
	struct shim_core *c = &s->core;
	struct v4l2_fwnode_endpoint *ep = &c->ep;

	switch (ep->bus_type) {
#ifdef SHIM_SOC_T21
	case V4L2_MBUS_PARALLEL:
	case V4L2_MBUS_BT656:
		attr->dbus_type = TX_SENSOR_DATA_INTERFACE_DVP;
		shim_fill_dvp(s);
		return 0;
#endif
	case V4L2_MBUS_CSI2_DPHY:
		break;
	default:
		pr_err("sensor_v4l2: unsupported bus type %d on %s\n", ep->bus_type,
		       dev_name(&c->client->dev));
		return -EINVAL;
	}

	if (!mipi_clk && !ep->nr_of_link_frequencies) {
		pr_err("sensor_v4l2: %s has no link-frequencies\n", dev_name(&c->client->dev));
		return -EINVAL;
	}

	attr->dbus_type = TX_SENSOR_DATA_INTERFACE_MIPI;
	attr->mipi.clk = mipi_clk ?: div_u64(ep->link_frequencies[0] * 2, HZ_PER_MHZ);
	attr->mipi.lans = ep->bus.mipi_csi2.num_data_lanes;
#if defined(SHIM_MIPI_SC) || defined(SHIM_SOC_T30)
	attr->mipi.mode = mipi_sony ? SENSOR_MIPI_SONY_MODE : SENSOR_MIPI_OTHER_MODE;
#endif
#ifdef SHIM_MIPI_SC
	attr->data_type = TX_SENSOR_DATA_TYPE_LINEAR;
#ifdef SHIM_XB2
	attr->mipi.settle_time_apative_en = 0;
	attr->expo_fs = 1;
#else
	attr->mipi.settle_time_apative_en = mipi_settle_adapt;
#endif
	attr->mipi.mipi_sc.sensor_csi_fmt = shim_csi_fmt(c->code);
	attr->mipi.mipi_sc.sensor_frame_mode = TX_SENSOR_DEFAULT_FRAME_MODE;
	attr->mipi.mipi_sc.sensor_mode = TX_SENSOR_DEFAULT_MODE;
	attr->mipi.image_twidth = c->width;
	attr->mipi.image_theight = c->height + mipi_ob;
	attr->mipi.mipi_sc.mipi_crop_start0y = mipi_ob;
#endif
#ifdef SHIM_ITEMS
	attr->mipi.index = 0;
	attr->mipi.mipi_sc.data_type_value = attr->mipi.mipi_sc.sensor_csi_fmt == TX_SENSOR_RAW12 ? RAW12 :
					     attr->mipi.mipi_sc.sensor_csi_fmt == TX_SENSOR_RAW8 ? RAW8 : RAW10;
#endif

	return 0;
}

static int shim_fill_attr(struct v4l2_shim *s)
{
	struct tx_isp_sensor_attribute *attr = &s->sensor.attr;
	struct tx_isp_video_in *video = &s->sensor.video;
	struct shim_core *c = &s->core;
	int ret;

	/* the first sensor takes the sensor= override, the second is always <name>s1 */
	snprintf(s->name, sizeof(s->name), "%s%s", s->idx ? c->client->name : sensor ?: c->client->name,
		 s->idx ? "s1" : "");
	attr->name = s->name;
	attr->chip_id = chip_id;
	attr->cbus_type = TX_SENSOR_CONTROL_INTERFACE_I2C;
	attr->cbus_mask = SHIM_SBUS_SAMPLE8 |
			  (reg_addr_bits == 16 ? SHIM_SBUS_ADDR16 : SHIM_SBUS_ADDR8);
	attr->cbus_device = c->client->addr;

	ret = shim_fill_bus(s);
	if (ret)
		return ret;

#ifdef SHIM_ITEMS
	attr->again.value = 1 << LOG2_GAIN_SHIFT;
	attr->again.min = 0;
	attr->again.max = c->gain_log2[c->n_gains - 1];
	attr->again.apply_delay = apply_delay;
	attr->dgain.apply_delay = apply_delay;
	attr->integration_time.value = c->exposure->val;
	attr->integration_time.apply_delay = apply_delay;
	attr->expo_fs = TX_SENSOR_EXPO_FRAME_START;
	video->fps.min = 1 << 16 | 1;
	video->fps.apply_delay = 1;
	video->hvflip_mode = shvflip ? TX_ISP_SENSOR_HVFLIP_HVFLIP : TX_ISP_SENSOR_HVFLIP_NOMAL;
	video->wdr = 0;
	video->state = TX_ISP_MODULE_DEINIT;
#else
	attr->max_again = c->gain_log2[c->n_gains - 1];
	attr->max_dgain = 0;
	attr->integration_time_apply_delay = apply_delay;
	attr->again_apply_delay = apply_delay;
	attr->dgain_apply_delay = SHIM_DGAIN_DELAY;
#if !defined(SHIM_SOC_T21) && !defined(SHIM_SOC_T30)
	video->shvflip = shvflip;
#endif
#endif
	attr->sensor_ctrl.alloc_again = shim_alloc_again_fn[s->idx];
	attr->sensor_ctrl.alloc_dgain = shim_alloc_dgain;

#ifdef SHIM_MULTI_SENSOR
	/*
	 * Frame synchronised pair: the sensors do the sync themselves (their
	 * driver programs the master and the slave); the ISP only has to know
	 * it runs two of them, with the vendor's delay between the switches.
	 */
	attr->expo_fs = 1;
	attr->fsync_attr.mode = n_shims > 1 ? fsync_mode : TX_ISP_SENSOR_FSYNC_MODE_CLOSE;
	attr->fsync_attr.call_times = 1;
	attr->fsync_attr.sdelay = 100;
#endif

	video->attr = attr;
	shim_fill_video(s);
#ifdef SHIM_SOC_T21
	/* the vendor driver sets it as well: the ISP re-reads the Bayer order */
	video->mbus_change = 1;
#endif
	shim_refresh_attr(s);

	return 0;
}

static void shim_log_bind(struct v4l2_shim *s)
{
	struct shim_core *c = &s->core;
	unsigned int i;

	if (verbose)
		for (i = 0; i < c->n_gains; i++)
			pr_info("sensor_v4l2: gain[%u] q10 %u log2 %u\n", i,
				c->gain_q10[i], c->gain_log2[i]);

	pr_info("sensor_v4l2: %s: %ux%u, %s, %u gain steps up to %u.%03ux, exposure %lld..%lld, %u fps\n",
		dev_name(&c->client->dev), c->width, c->height,
		s->sensor.attr.dbus_type == TX_SENSOR_DATA_INTERFACE_MIPI ? "MIPI" : "DVP",
		c->n_gains, c->gain_q10[c->n_gains - 1] / 1024,
		(c->gain_q10[c->n_gains - 1] % 1024) * 1000 / 1024,
		c->exposure->minimum, c->exposure->maximum, c->fps >> 16);
	if (s->sensor.attr.dbus_type == TX_SENSOR_DATA_INTERFACE_MIPI)
		pr_info("sensor_v4l2: %s: %u lanes, %u Mbit/s\n", dev_name(&c->client->dev),
			s->sensor.attr.mipi.lans, s->sensor.attr.mipi.clk);
}

static void shim_free(struct v4l2_shim *s, bool registered)
{
	if (registered) {
#ifdef SHIM_FOREIGN_SENSOR
		tx_isp_foreign_sensor_unregister(&s->sensor.sd);
#else
		tx_isp_foreign_subdev_unregister(s->core.client);
#endif
		tx_isp_subdev_deinit(&s->sensor.sd);
		tx_isp_sinfo_driver_del(&s->name_drv);
	}
	shim_core_unbind(&s->core);
	kfree(s);
}

/* The sensors are registered one after the other: sinfo hands out its slots in that order */
static int shim_register(struct v4l2_shim *s)
{
	int ret;

	/* sinfo wants an i2c_driver for the sensor's name; it is never registered */
	s->name_drv.driver.name = s->name;
	tx_isp_sinfo_driver_add(&s->name_drv, s->core.client->addr, THIS_MODULE);

	shim_pdev[s->idx].name = s->name;
	ret = tx_isp_subdev_init(&shim_pdev[s->idx], &s->sensor.sd, &shim_ops);
	if (ret)
		goto err_sinfo;
	tx_isp_set_subdevdata(&s->sensor.sd, s->core.client);
	tx_isp_set_subdev_hostdata(&s->sensor.sd, &s->sensor);

#ifdef SHIM_FOREIGN_SENSOR
	ret = tx_isp_foreign_sensor_register(s->core.client->adapter->nr, s->core.client->addr,
					     &s->sensor.sd);
#else
	ret = tx_isp_foreign_subdev_register(s->core.client, &s->sensor.sd, THIS_MODULE);
#endif
	if (ret)
		goto err_deinit;

	return 0;

err_deinit:
	tx_isp_subdev_deinit(&s->sensor.sd);
err_sinfo:
	tx_isp_sinfo_driver_del(&s->name_drv);

	return ret;
}

static int __init shim_module_init(void)
{
	unsigned int i;
	int ret;

#ifdef SHIM_OWN_MATH
	shim_exp_tab_init();
#endif

#ifdef SHIM_PRIVATE_DRIVER
	if (private_driver_get_interface())
		return -EIO;
#endif

	/*
	 * Bind every client the device tree gives a sensor endpoint, up to what
	 * the firmware runs. The module parameters pick the first one.
	 */
	for (i = 0; i < SHIM_MAX_SENSORS; i++) {
		struct v4l2_shim *s = kzalloc(sizeof(*s), GFP_KERNEL);

		if (!s) {
			ret = -ENOMEM;
			goto err;
		}
		s->idx = i;
		s->core.gain_db = gain_db;
		s->core.force_code = mbus_code;
		shims[i] = s;
		ret = shim_core_bind(&s->core, i ? -1 : i2c_adapter_nr, i ? 0 : i2c_addr,
				     i ? shims[0]->core.client : NULL);
		if (ret) {
			kfree(s);
			shims[i] = NULL;
			/* the second sensor is optional */
			if (i && ret == -ENODEV)
				break;
			goto err;
		}
		n_shims++;
	}

	for (i = 0; i < n_shims; i++) {
		ret = shim_fill_attr(shims[i]);
		if (ret)
			goto err;
	}

	for (i = 0; i < n_shims; i++) {
		ret = shim_register(shims[i]);
		if (ret)
			goto err_reg;
		shim_log_bind(shims[i]);
	}

	return 0;

err_reg:
	while (i--)
		shim_free(shims[i], true), shims[i] = NULL;
err:
	for (i = 0; i < n_shims; i++)
		if (shims[i])
			shim_free(shims[i], false), shims[i] = NULL;
	n_shims = 0;

	return ret;
}

static void __exit shim_module_exit(void)
{
	unsigned int i;

	for (i = n_shims; i--;)
		shim_free(shims[i], true);
}

module_init(shim_module_init);
module_exit(shim_module_exit);

MODULE_DESCRIPTION("V4L2 camera sensor subdev as the tx-isp sensor");
MODULE_LICENSE("GPL");
